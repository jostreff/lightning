#include <QtTest/QtTest>
#include <QClipboard>
#include <QGuiApplication>
#include <QMimeData>

#include <QTemporaryDir>
#include <QImage>
#include <QBuffer>
#include <QRegularExpression>
#include <QtMath>
#include "media/MediaImageProvider.h"
#include "support/SettledClick.h"

#include <QQmlApplicationEngine>
#include <QQmlExpression>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>

#include "app/AppController.h"
#include "app/ForwardController.h"
#include "app/SettingsManager.h"
#include "app/ShortcutRegistry.h"
#include "auth/AuthManager.h"
#include "models/MessageComposer.h"
#include "threads/ThreadController.h"
#include "matrix/MockMatrixClient.h"
#include "media/MediaBridge.h"
#include "media/MediaPlaybackController.h"
#include "media/MediaVisibilityStore.h"
#include "models/TimelineModel.h"

namespace {
constexpr int kSignalTimeoutMs = 3000;
class ReplyMediaClient final : public MockMatrixClient
{
public:
    bool supportsMediaBridge() const override { return true; }
    quint64 fetchMedia(const QString &, int, int) override { return ++lastOp; }
    quint64 lastOp = 0;
};
}

class MediaPlaceholderQmlTest : public QObject
{
    Q_OBJECT

private:
    struct Delegate {
        std::unique_ptr<QQmlApplicationEngine> engine;
        std::unique_ptr<QQuickWindow> window;
        QQuickItem *root = nullptr;
        QStringList warnings;
    };

    static QVariantMap baseFixture(AppController &controller)
    {
        QVariantMap fixture;
        const auto roles = controller.timeline()->roleNames();
        for (auto it = roles.cbegin(); it != roles.cend(); ++it)
            fixture.insert(QString::fromUtf8(it.value()), QVariant{});
        fixture.insert(QStringLiteral("isVirtual"), false);
        fixture.insert(QStringLiteral("isStateActivity"), false);
        fixture.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
        fixture.insert(QStringLiteral("showSenderIdentity"), true);
        fixture.insert(QStringLiteral("eventId"), QStringLiteral("$fixture"));
        fixture.insert(QStringLiteral("itemId"), QStringLiteral("fixture-item"));
        fixture.insert(QStringLiteral("sender"),
                       QStringLiteral("@fixture:mock.local"));
        fixture.insert(QStringLiteral("senderDisplayName"),
                       QStringLiteral("Fixture"));
        fixture.insert(QStringLiteral("senderInitials"), QStringLiteral("F"));
        fixture.insert(QStringLiteral("body"), QString{});
        fixture.insert(QStringLiteral("eventType"), 0);
        fixture.insert(QStringLiteral("status"), 0);
        fixture.insert(QStringLiteral("isOwn"), false);
        fixture.insert(QStringLiteral("timestamp"),
                       QDateTime::currentDateTimeUtc());
        fixture.insert(QStringLiteral("redacted"), false);
        fixture.insert(QStringLiteral("edited"), false);
        fixture.insert(QStringLiteral("isEncrypted"), false);
        fixture.insert(QStringLiteral("isDecrypted"), false);
        fixture.insert(QStringLiteral("undecryptable"), false);
        fixture.insert(QStringLiteral("errorKind"), QString{});
        fixture.insert(QStringLiteral("isImage"), false);
        fixture.insert(QStringLiteral("isFile"), false);
        fixture.insert(QStringLiteral("isVideo"), false);
        fixture.insert(QStringLiteral("isAudio"), false);
        fixture.insert(QStringLiteral("isSticker"), false);
        fixture.insert(QStringLiteral("mediaIsVoice"), false);
        fixture.insert(QStringLiteral("mediaDurationMs"), 0);
        fixture.insert(QStringLiteral("mediaWidth"), 0);
        fixture.insert(QStringLiteral("mediaHeight"), 0);
        fixture.insert(QStringLiteral("mediaSize"), 0);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), false);
        fixture.insert(QStringLiteral("mediaThumbAvailable"), false);
        fixture.insert(QStringLiteral("mediaKey"), QString{});
        fixture.insert(QStringLiteral("mediaFilename"), QString{});
        fixture.insert(QStringLiteral("mediaUrl"), QUrl{});
        fixture.insert(QStringLiteral("mediaThumbUrl"), QUrl{});
        fixture.insert(QStringLiteral("mediaMimetype"), QString{});
        fixture.insert(QStringLiteral("reactions"), QVariantList{});
        fixture.insert(QStringLiteral("replyToEventId"), QString{});
        fixture.insert(QStringLiteral("isThreadRoot"), false);
        fixture.insert(QStringLiteral("mentionsMe"), false);
        fixture.insert(QStringLiteral("mentionsRoom"), false);
        fixture.insert(QStringLiteral("isLocalEcho"), false);
        return fixture;
    }

    static void collectItems(QQuickItem *item, const QString &name,
                             QList<QQuickItem *> &out)
    {
        if (!item)
            return;
        if (item->objectName() == name)
            out.append(item);
        const auto children = item->childItems();
        for (QQuickItem *child : children)
            collectItems(child, name, out);
    }

    static QList<QQuickItem *> gridTiles(QQuickItem *root)
    {
        auto *grid = root->findChild<QQuickItem *>(QStringLiteral("imageGrid"));
        QList<QQuickItem *> tiles;
        collectItems(grid, QStringLiteral("imageGridTile"), tiles);
        std::sort(tiles.begin(), tiles.end(), [](QQuickItem *a, QQuickItem *b) {
            return a->property("index").toInt() < b->property("index").toInt();
        });
        return tiles;
    }

    static QVariantMap galleryItem(const QString &key, const QString &kind,
                                   const QString &filename)
    {
        QVariantMap item;
        item.insert(QStringLiteral("mediaKey"), key);
        item.insert(QStringLiteral("kind"), kind);
        item.insert(QStringLiteral("filename"), filename);
        item.insert(QStringLiteral("mimetype"),
                    kind == QLatin1String("image") ? QStringLiteral("image/png")
                                                   : QStringLiteral("application/pdf"));
        item.insert(QStringLiteral("size"), 1024);
        item.insert(QStringLiteral("width"), 1280);
        item.insert(QStringLiteral("height"), 720);
        item.insert(QStringLiteral("durationMs"), 0);
        item.insert(QStringLiteral("thumbAvailable"), false);
        return item;
    }

    static QVariantMap gridItem(const QString &eventId, const QString &stableId)
    {
        QVariantMap item;
        item.insert(QStringLiteral("eventId"), eventId);
        item.insert(QStringLiteral("stableId"), stableId);
        item.insert(QStringLiteral("mediaKey"), eventId);
        item.insert(QStringLiteral("filename"), eventId.mid(1) + QStringLiteral(".jpg"));
        item.insert(QStringLiteral("mimetype"), QStringLiteral("image/jpeg"));
        item.insert(QStringLiteral("width"), 1600);
        item.insert(QStringLiteral("height"), 900);
        item.insert(QStringLiteral("sourceAvailable"), false);
        item.insert(QStringLiteral("thumbAvailable"), false);
        item.insert(QStringLiteral("mediaUrl"), QUrl{});
        item.insert(QStringLiteral("mediaThumbUrl"), QUrl{});
        return item;
    }

    static QVariantMap gridLeaderFixture(AppController &controller)
    {
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1600);
        fixture.insert(QStringLiteral("mediaHeight"), 900);
        fixture.insert(QStringLiteral("mediaFilename"), QStringLiteral("fixture.jpg"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("fixture.jpg"));
        fixture.insert(QStringLiteral("mediaMimetype"), QStringLiteral("image/jpeg"));
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));
        fixture.insert(QStringLiteral("imageGridIndex"), 0);
        fixture.insert(QStringLiteral("imageGridItems"), QVariantList{
            gridItem(QStringLiteral("$fixture"), QStringLiteral("fixture-item")),
            gridItem(QStringLiteral("$second"), QStringLiteral("second-item")),
            gridItem(QStringLiteral("$third"), QStringLiteral("third-item")),
        });
        return fixture;
    }

    bool createDelegate(AppController &controller, const QVariantMap &fixture,
                        Delegate &out, const QVariantMap &initial = {})
    {
        out.engine = std::make_unique<QQmlApplicationEngine>();
        out.engine->addImageProvider(QStringLiteral("lightning-media"),
                                    new MediaImageProvider(controller.mediaBridge()));
        if (!initial.isEmpty())
            out.engine->setInitialProperties(initial);
        connect(out.engine.get(), &QQmlEngine::warnings, this,
                [&out](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        out.warnings << e.toString();
                });
        out.engine->rootContext()->setContextProperty("app", &controller);
        out.engine->rootContext()->setContextProperty("model", fixture);
        QSignalSpy createdSpy(out.engine.get(),
                              &QQmlApplicationEngine::objectCreated);
        out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                                   QStringLiteral("MessageDelegate"));
        if (createdSpy.isEmpty() && !createdSpy.wait(kSignalTimeoutMs))
            return false;
        out.root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        if (!out.root)
            return false;
        out.window = std::make_unique<QQuickWindow>();
        out.window->resize(700, 480);
        out.root->setParentItem(out.window->contentItem());
        out.root->setWidth(640);
        out.window->show();
        QCoreApplication::processEvents();
        return true;
    }

    static QString utdLabelText(QQuickItem *root)
    {
        auto *actions = root->findChild<QQuickItem *>(
            QStringLiteral("undecryptableActions"));
        if (!actions)
            return {};
        for (auto *child : actions->childItems()) {
            const QString text = child->property("text").toString();
            if (!text.isEmpty()
                && text != QStringLiteral("Retry decryption")
                && text != QStringLiteral("Security settings"))
                return text;
        }
        return {};
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("media-placeholder-qml-test"));
    }

    void imageWithKnownDimensionsReservesAspectBox()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 800);
        fixture.insert(QStringLiteral("mediaHeight"), 600);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("photo.jpg"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("photo.jpg"));
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *skeleton = d.root->findChild<QQuickItem *>(
            QStringLiteral("imageSkeleton"));
        QVERIFY(skeleton != nullptr);
        QVERIFY(skeleton->isVisible());
        QVERIFY(qAbs(skeleton->width() - 360.0) < 1.0);
        QVERIFY(qAbs(skeleton->height() - 270.0) < 1.0);
        QCOMPARE(d.warnings, QStringList{});
    }

    void imageReleasesItsSourceOutsideTheRetentionBandWithoutChangingGeometry()
    {
        AppController controller(AppController::MockBackend);
        QTemporaryDir pictures;
        QVERIFY(pictures.isValid());
        const QString path = pictures.filePath(QStringLiteral("picture.png"));
        QImage pixels(4, 4, QImage::Format_ARGB32_Premultiplied);
        pixels.fill(Qt::red);
        QVERIFY(pixels.save(path));
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 320);
        fixture.insert(QStringLiteral("mediaHeight"), 200);
        fixture.insert(QStringLiteral("mediaUrl"), QUrl::fromLocalFile(path));
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *image = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageStillImage"));
        QVERIFY(image != nullptr);
        QTRY_VERIFY(!image->property("source").toUrl().isEmpty());
        const QUrl source = image->property("source").toUrl();
        const qreal height = d.root->height();
        QVERIFY(d.root->setProperty("mediaPixmapRetained", false));
        QTRY_VERIFY(image->property("source").toUrl().isEmpty());
        QCOMPARE(d.root->height(), height);
        QVERIFY(d.root->setProperty("mediaPixmapRetained", true));
        QTRY_COMPARE(image->property("source").toUrl(), source);
        QCOMPARE(d.root->height(), height);
    }

    void aGalleryRendersEveryAttachment()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaFilename"), QStringLiteral("before.png"));
        fixture.insert(QStringLiteral("body"), QString{});
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));
        fixture.insert(QStringLiteral("galleryItems"), QVariantList{
            galleryItem(QStringLiteral("$fixture"), QStringLiteral("image"),
                        QStringLiteral("before.png")),
            galleryItem(QStringLiteral("$fixture#item1"), QStringLiteral("image"),
                        QStringLiteral("after.png")),
            galleryItem(QStringLiteral("$fixture#item2"), QStringLiteral("file"),
                        QStringLiteral("notes.pdf")),
        });

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QTRY_VERIFY(d.root->findChild<QQuickItem *>(
                        QStringLiteral("messageGallery")) != nullptr);
        QVERIFY(d.root->findChild<QQuickItem *>(QStringLiteral("imageMedia"))
                == nullptr);
        QList<QQuickItem *> tiles;
        collectItems(d.root, QStringLiteral("messageGalleryTile"), tiles);
        QCOMPARE(tiles.size(), 2);
        QVERIFY(tiles.at(0)->width() >= 48.0);
        QCOMPARE(tiles.at(0)->width(), tiles.at(0)->height());
        QCOMPARE(tiles.at(0)->width(), tiles.at(1)->width());
        QCOMPARE(tiles.at(0)->y(), tiles.at(1)->y());
        QVERIFY(tiles.at(1)->x() > tiles.at(0)->x());
        QList<QQuickItem *> files;
        collectItems(d.root, QStringLiteral("messageGalleryFile"), files);
        QCOMPARE(files.size(), 1);
        QVERIFY(files.at(0)->height() > 0.0);
        auto *body = d.root->findChild<QQuickItem *>(QStringLiteral("messageBody"));
        QVERIFY(!body || !body->isVisible());
        QCOMPARE(d.warnings, QStringList{});
    }

    void aGalleryTileFetchesNothingOutsideTheBandOrWhileHidden()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setSupportsMediaBridgeForTest(true);
        QVERIFY(controller.mediaBridge()->supported());
        const auto misses = [&controller] {
            return controller.mediaBridge()->healthSnapshot()
                .value(QStringLiteral("cacheMisses")).toLongLong();
        };

        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaFilename"), QStringLiteral("before.png"));
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));
        fixture.insert(QStringLiteral("galleryItems"), QVariantList{
            galleryItem(QStringLiteral("$fixture"), QStringLiteral("image"),
                        QStringLiteral("before.png")),
            galleryItem(QStringLiteral("$fixture#item1"), QStringLiteral("image"),
                        QStringLiteral("after.png")),
        });

        const qint64 beforeBand = misses();
        Delegate out;
        QVERIFY(createDelegate(controller, fixture, out,
                               { { QStringLiteral("mediaInBand"), false } }));
        QTRY_VERIFY(out.root->findChild<QQuickItem *>(
                        QStringLiteral("messageGallery")) != nullptr);
        QCoreApplication::processEvents();
        QCOMPARE(misses() - beforeBand, qint64(0));
        out.root->setProperty("mediaInBand", true);
        QTRY_COMPARE(misses() - beforeBand, qint64(2));

        controller.mediaVisibility()->hide(QStringLiteral("$fixture"));
        const qint64 beforeHidden = misses();
        QVariantMap other = fixture;
        other.insert(QStringLiteral("eventId"), QStringLiteral("$fixture2"));
        QVariantList items = fixture.value(QStringLiteral("galleryItems")).toList();
        for (int i = 0; i < items.size(); ++i) {
            QVariantMap item = items.at(i).toMap();
            item.insert(QStringLiteral("mediaKey"),
                        item.value(QStringLiteral("mediaKey")).toString() + QStringLiteral("-h"));
            items[i] = item;
        }
        other.insert(QStringLiteral("galleryItems"), items);
        Delegate hidden;
        QVERIFY(createDelegate(controller, other, hidden));
        QTRY_VERIFY(hidden.root->property("mediaHidden").toBool());
        QCoreApplication::processEvents();
        QCOMPARE(misses() - beforeHidden, qint64(0));
        controller.mediaVisibility()->show(QStringLiteral("$fixture"));
        QTRY_COMPARE(misses() - beforeHidden, qint64(2));
        QCOMPARE(out.warnings, QStringList{});
        QCOMPARE(hidden.warnings, QStringList{});
    }

    void aGalleryRowOffersNoSingleAttachmentActions()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setSupportsMediaBridgeForTest(true);
        QVERIFY(controller.mediaBridge()->supported());
        QVariantMap single = baseFixture(controller);
        single.insert(QStringLiteral("isImage"), true);
        single.insert(QStringLiteral("mediaFilename"), QStringLiteral("before.png"));
        single.insert(QStringLiteral("mediaSourceAvailable"), true);
        single.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));
        QVariantMap gallery = single;
        gallery.insert(QStringLiteral("galleryItems"), QVariantList{
            galleryItem(QStringLiteral("$fixture"), QStringLiteral("image"),
                        QStringLiteral("before.png")),
            galleryItem(QStringLiteral("$fixture#item1"), QStringLiteral("image"),
                        QStringLiteral("after.png")),
        });
        const auto menuItemVisible = [&](const QVariantMap &fixture,
                                         const QString &name) {
            Delegate d;
            if (!createDelegate(controller, fixture, d))
                return QStringLiteral("no delegate");
            QMetaObject::invokeMethod(d.root, "openContextMenu",
                                      Q_ARG(QVariant, 10), Q_ARG(QVariant, 10),
                                      Q_ARG(QVariant, false));
            auto *menu = d.root->findChild<QObject *>(
                QStringLiteral("messageContextMenu"));
            if (!menu)
                return QStringLiteral("no menu");
            for (int waited = 0; !menu->property("opened").toBool()
                                 && waited < kSignalTimeoutMs; waited += 20)
                QTest::qWait(20);
            if (!menu->property("opened").toBool())
                return QStringLiteral("menu never opened");
            auto *item = menu->findChild<QObject *>(name);
            if (!item)
                return QStringLiteral("no item");
            return item->property("visible").toBool() ? QStringLiteral("visible")
                                                      : QStringLiteral("hidden");
        };
        for (const QString &name : { QStringLiteral("forwardMessageMenuItem"),
                                     QStringLiteral("saveMediaMenuItem"),
                                     QStringLiteral("copyImageMenuItem") }) {
            QCOMPARE(menuItemVisible(single, name), QStringLiteral("visible"));
            QCOMPARE(menuItemVisible(gallery, name), QStringLiteral("hidden"));
        }

        const auto selectable = [&](const QVariantMap &fixture) {
            Delegate d;
            if (!createDelegate(controller, fixture, d))
                return QStringLiteral("no delegate");
            return d.root->property("rowSelectable").toBool()
                ? QStringLiteral("selectable") : QStringLiteral("not selectable");
        };
        QCOMPARE(selectable(single), QStringLiteral("selectable"));
        QCOMPARE(selectable(gallery), QStringLiteral("not selectable"));
    }

    void replyThumbnailReleasesAndReloadsWithoutSourceBindingLoops_data()
    {
        QTest::addColumn<bool>("decodeError");
        QTest::newRow("ready") << false;
        QTest::newRow("decode-error") << true;
    }

    void replyThumbnailReleasesAndReloadsWithoutSourceBindingLoops()
    {
        QFETCH(bool, decodeError);
        QTest::failOnWarning(QRegularExpression(QStringLiteral("QQuickPixmap:.*")));
        ReplyMediaClient client;
        AppController controller(AppController::MockBackend);
        controller.mediaBridge()->setClient(&client);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("body"), QStringLiteral("reply"));
        fixture.insert(QStringLiteral("replyToEventId"), QStringLiteral("$target"));
        fixture.insert(QStringLiteral("replyToMediaKey"), QStringLiteral("$target"));
        fixture.insert(QStringLiteral("replyToSender"), QStringLiteral("Sender"));
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *image = d.root->findChild<QQuickItem *>(QStringLiteral("replyQuoteThumbnail"));
        QVERIFY(image);
        QTRY_VERIFY(client.lastOp > 0);
        QImage pixels(8, 8, QImage::Format_ARGB32_Premultiplied);
        pixels.fill(Qt::red);
        QByteArray bytes;
        QBuffer buffer(&bytes);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(pixels.save(&buffer, "PNG"));
        if (decodeError)
            bytes = QByteArrayLiteral("invalid raster fixture");
        Q_EMIT client.mediaReady(client.lastOp, QStringLiteral("$target"), 1,
                                bytes, QStringLiteral("image/png"), QString{});
        const int expectedStatus = decodeError ? 3 : 1;
        QTRY_COMPARE(image->property("status").toInt(), expectedStatus);
        const QUrl source = image->property("source").toUrl();
        QVERIFY(!source.isEmpty());
        d.root->setVisible(false);
        QVERIFY(d.root->setProperty("mediaPixmapRetained", false));
        QTRY_VERIFY(image->property("source").toUrl().isEmpty());
        QVERIFY(d.root->setProperty("mediaPixmapRetained", true));
        d.root->setVisible(true);
        QTRY_COMPARE(image->property("source").toUrl(), source);
        QTRY_COMPARE(image->property("status").toInt(), expectedStatus);
        QVERIFY(d.root->setProperty("mediaPixmapRetained", false));
        QTRY_VERIFY(image->property("source").toUrl().isEmpty());
        for (const QString &warning : d.warnings)
            QVERIFY2(!warning.contains(QStringLiteral("Binding loop")), qPrintable(warning));
    }

    void aReplyQuoteLabelsAWordlessTargetByKind()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("body"), QStringLiteral("nice"));
        fixture.insert(QStringLiteral("replyToEventId"), QStringLiteral("$g"));
        fixture.insert(QStringLiteral("replyToSender"), QStringLiteral("Seikm"));
        fixture.insert(QStringLiteral("replyToPreview"), QString{});
        const auto quoteText = [&](const QString &kind, int count) {
            QVariantMap f = fixture;
            f.insert(QStringLiteral("replyToKind"), kind);
            f.insert(QStringLiteral("replyToCount"), count);
            Delegate d;
            if (!createDelegate(controller, f, d))
                return QStringLiteral("<no delegate>");
            auto *label = d.root->findChild<QQuickItem *>(
                QStringLiteral("replyQuoteBody"));
            if (!d.warnings.isEmpty())
                return QStringLiteral("<warnings> ") + d.warnings.join(QLatin1Char('|'));
            return label ? label->property("text").toString()
                         : QStringLiteral("<no label>");
        };
        const QString two = quoteText(QStringLiteral("image"), 2);
        QVERIFY2(two.startsWith(QStringLiteral("2 image")), qPrintable(two));
        const QString three = quoteText(QStringLiteral("file"), 3);
        QVERIFY2(three.startsWith(QStringLiteral("3 attachment")), qPrintable(three));
        QCOMPARE(quoteText(QStringLiteral("image"), 0), QStringLiteral("Image"));
        QCOMPARE(quoteText(QString{}, 0),
                 QStringLiteral("(original message not loaded)"));
    }

    void imageWithoutDimensionsReservesBoundedDefault()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("photo.jpg"));
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *skeleton = d.root->findChild<QQuickItem *>(
            QStringLiteral("imageSkeleton"));
        QVERIFY(skeleton != nullptr);
        QVERIFY(skeleton->isVisible());
        QVERIFY(skeleton->width() >= 240.0);
        QVERIFY(skeleton->height() >= 120.0);
        QVERIFY(skeleton->height() <= 320.0);
        QCOMPARE(d.warnings, QStringList{});
    }

    void videoReservesThumbnailGeometryWithDuration()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1280);
        fixture.insert(QStringLiteral("mediaHeight"), 720);
        fixture.insert(QStringLiteral("mediaDurationMs"), 83000);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("clip.mp4"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);
        const qreal maxW = video->property("maxW").toReal();
        const qreal minControlW = video->property("minControlW").toReal();
        const qreal ratio = 720.0 / 1280.0;
        qreal expectedW = qMin(1280.0, maxW);
        if (expectedW * ratio > 400.0)
            expectedW = 400.0 / ratio;
        expectedW = qMax(minControlW, expectedW);
        QVERIFY(qAbs(video->implicitWidth() - expectedW) < 1.0);
        QVERIFY(qAbs(video->implicitHeight()
                     - qMin(400.0, expectedW * ratio)) < 1.0);
        QVERIFY(video->implicitWidth() >= 400.0);
        bool foundDuration = false;
        const auto labels = video->findChildren<QQuickItem *>();
        for (auto *child : labels) {
            if (child->property("text").toString() == QStringLiteral("1:23"))
                foundDuration = true;
        }
        QVERIFY(foundDuration);
        QCOMPARE(d.warnings, QStringList{});
    }

    void videoWithoutThumbnailShowsStyledPlaceholder()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1280);
        fixture.insert(QStringLiteral("mediaHeight"), 720);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("clip.mp4"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);
        auto *placeholder = video->findChild<QQuickItem *>(
            QStringLiteral("videoNoThumbPlaceholder"));
        QVERIFY(placeholder != nullptr);
        QVERIFY(placeholder->isVisible());
        bool foundName = false;
        const auto children = placeholder->findChildren<QQuickItem *>();
        for (auto *child : children) {
            if (child->property("text").toString()
                == QStringLiteral("clip.mp4"))
                foundName = true;
        }
        QVERIFY(foundName);
        QCOMPARE(d.warnings, QStringList{});
    }

    void thePlaceholderNameDoesNotRunThroughThePlayButton()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1280);
        fixture.insert(QStringLiteral("mediaHeight"), 720);
        fixture.insert(QStringLiteral("mediaDurationMs"), 90000);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("F3-no-thumbnail-8MB.mp4"));
        fixture.insert(QStringLiteral("body"),
                       QStringLiteral("F3-no-thumbnail-8MB.mp4"));
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);
        auto *name = video->findChild<QQuickItem *>(
            QStringLiteral("videoPlaceholderName"));
        auto *glyph = video->findChild<QQuickItem *>(
            QStringLiteral("videoCoverGlyph"));
        QVERIFY(name != nullptr && name->isVisible());
        QVERIFY(glyph != nullptr);
        QQuickItem *circle = glyph->parentItem();
        const QRectF n(name->mapToItem(video, QPointF(0, 0)),
                       QSizeF(name->width(), name->height()));
        const QRectF c(circle->mapToItem(video, QPointF(0, 0)),
                       QSizeF(circle->width(), circle->height()));
        QVERIFY2(!n.intersects(c),
                 qPrintable(QStringLiteral("name %1,%2 %3x%4 overlaps the play "
                                           "circle %5,%6 %7x%8")
                     .arg(n.x()).arg(n.y()).arg(n.width()).arg(n.height())
                     .arg(c.x()).arg(c.y()).arg(c.width()).arg(c.height())));
        QVERIFY(n.bottom() <= video->height());
        QCOMPARE(d.warnings, QStringList{});
    }

    void portraitVideoControlsRemainReachable()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 720);
        fixture.insert(QStringLiteral("mediaHeight"), 1280);
        fixture.insert(QStringLiteral("mediaDurationMs"), 66000);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"),
                       QStringLiteral("fixture-video"));
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("clip.mp4"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);
        QVERIFY(video->implicitWidth() >= 260.0 - 0.5);
        QVERIFY(video->implicitHeight() <= 440.0 + 0.5);

        QVERIFY(video->setProperty("playerActive", true));
        QCoreApplication::processEvents();
        auto *bar = video->findChild<QQuickItem *>(
            QStringLiteral("videoControlBar"));
        QVERIFY(bar != nullptr);
        auto *card = video->findChild<QQuickItem *>(
            QStringLiteral("videoPlayerCard"));
        QVERIFY(card != nullptr);
        QVERIFY(bar->property("compact").toBool());
        auto *seek = bar->findChild<QQuickItem *>(
            QStringLiteral("videoSeekSlider"));
        QVERIFY(seek != nullptr);
        QVERIFY2(seek->width() >= 120.0,
                 qPrintable(QStringLiteral("the seek track is %1 px")
                                .arg(seek->width())));
        const QStringList required = {
            QStringLiteral("videoPlayPauseButton"),
            QStringLiteral("videoSeekSlider"),
            QStringLiteral("videoTimeLabel"),
            QStringLiteral("videoExpandButton"),
            QStringLiteral("videoCardCloseButton"),
            QStringLiteral("videoMuteButton"),
        };
        for (const QString &name : required) {
            auto *control = card->findChild<QQuickItem *>(name);
            QVERIFY2(control, qPrintable(name));
            QVERIFY2(control->isVisible(), qPrintable(name));
            const QPointF topLeft =
                control->mapToItem(video, QPointF(0, 0));
            const QPointF bottomRight = control->mapToItem(
                video, QPointF(control->width(), control->height()));
            QVERIFY2(topLeft.x() >= -0.5, qPrintable(name));
            QVERIFY2(bottomRight.x() <= video->width() + 0.5,
                     qPrintable(name));
            QVERIFY2(bottomRight.y() <= video->height() + 0.5,
                     qPrintable(name));
        }
        auto *speed = bar->findChild<QQuickItem *>(
            QStringLiteral("videoSpeedButton"));
        QVERIFY(speed);
        QVERIFY2(!speed->isVisible(),
                 "speed is what yields to the overflow menu in a tight card");
        auto *barClose = bar->findChild<QQuickItem *>(
            QStringLiteral("videoCloseButton"));
        QVERIFY(barClose);
        QVERIFY(!barClose->isVisible());

        auto *volume = bar->findChild<QQuickItem *>(
            QStringLiteral("videoMuteButton"));
        QVERIFY(volume != nullptr);
        auto *slider = volume->findChild<QQuickItem *>(
            QStringLiteral("videoVolumeSlider"));
        QVERIFY2(slider != nullptr,
                 "the tight card's volume control carries no level slider, "
                 "so volume can still only be toggled on or off");
    }

    // The player's bar shows the event's declared length until the player
    // reports its own, and "–:–" when neither is known; "0:00 / 0:00" read as
    // an empty clip. The mock bridge cannot fetch, so the player never loads
    // and the declared length is all the bar has.
    void theVideoBarShowsTheDeclaredLengthOrAnUnknownOne()
    {
        const QList<QPair<int, QString>> cases = {
            { 83000, QStringLiteral("0:00 / 1:23") },
            { 0, QStringLiteral("0:00 / \u2013:\u2013") },
        };
        for (const auto &c : cases) {
            AppController controller(AppController::MockBackend);
            QVariantMap fixture = baseFixture(controller);
            fixture.insert(QStringLiteral("isVideo"), true);
            fixture.insert(QStringLiteral("mediaWidth"), 1280);
            fixture.insert(QStringLiteral("mediaHeight"), 720);
            fixture.insert(QStringLiteral("mediaDurationMs"), c.first);
            fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
            fixture.insert(QStringLiteral("mediaKey"),
                           QStringLiteral("fixture-video"));
            fixture.insert(QStringLiteral("mediaFilename"),
                           QStringLiteral("clip.mp4"));
            fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

            Delegate d;
            QVERIFY(createDelegate(controller, fixture, d));
            auto *video = d.root->findChild<QQuickItem *>(
                QStringLiteral("videoMedia"));
            QVERIFY(video != nullptr);
            QVERIFY(video->setProperty("playerActive", true));
            QTRY_VERIFY(video->findChild<QQuickItem *>(
                            QStringLiteral("videoTimeLabel")) != nullptr);
            auto *label = video->findChild<QQuickItem *>(
                QStringLiteral("videoTimeLabel"));
            QTRY_COMPARE(label->property("text").toString(), c.second);
            QCOMPARE(d.warnings, QStringList{});
        }
    }

    void endedVideoReturnsToTheCoverInsteadOfABlackCard()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1280);
        fixture.insert(QStringLiteral("mediaHeight"), 720);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"),
                       QStringLiteral("fixture-video-ended"));
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("clip.mp4"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);

        QVERIFY(video->setProperty("playerActive", true));
        QCoreApplication::processEvents();
        auto *card = video->findChild<QQuickItem *>(
            QStringLiteral("videoPlayerCard"));
        QVERIFY(card != nullptr);

        QVERIFY2(QMetaObject::invokeMethod(card, "handleEndOfMedia"),
                 "VideoPlayerCard has no handleEndOfMedia() to drive — "
                 "EndOfMedia is not handled at all");

        QTRY_VERIFY(!video->property("playerActive").toBool());
        QTRY_VERIFY(video->findChild<QQuickItem *>(
                        QStringLiteral("videoPlayerCard")) == nullptr);
    }

    void theVideoCoverOffersResumeAndReplay()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        const QString key = QStringLiteral("$video-resume");
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1280);
        fixture.insert(QStringLiteral("mediaHeight"), 720);
        fixture.insert(QStringLiteral("mediaDurationMs"), 180000);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), key);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("clip.mp4"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);
        auto *chip = video->findChild<QQuickItem *>(
            QStringLiteral("videoResumeChip"));
        auto *glyph = video->findChild<QQuickItem *>(
            QStringLiteral("videoCoverGlyph"));
        QVERIFY2(chip && glyph, "the cover has no resume chip or glyph");
        QVERIFY(!chip->isVisible());
        QCOMPARE(glyph->property("name").toString(),
                 QStringLiteral("play_arrow"));

        MediaPlaybackController *playback = controller.playback();
        playback->rememberVideoPosition(key, 55400, 180000);
        QTRY_VERIFY(chip->isVisible());
        bool saysWhere = false;
        for (auto *child : chip->findChildren<QQuickItem *>()) {
            if (child->property("text").toString().contains(
                    QStringLiteral("0:55")))
                saysWhere = true;
        }
        QVERIFY2(saysWhere, "the resume chip does not name 0:55");

        playback->markVideoFinished(key);
        QTRY_VERIFY(!chip->isVisible());
        QCOMPARE(glyph->property("name").toString(),
                 QStringLiteral("refresh"));

        playback->forgetResumePositions();
        QTRY_COMPARE(glyph->property("name").toString(),
                     QStringLiteral("play_arrow"));
        QCOMPARE(d.warnings, QStringList{});
    }

    void theVideoCoverIsAKeyboardButtonThatSaysWhatPlayDoes()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setSupportsMediaBridgeForTest(true);
        QVariantMap fixture = baseFixture(controller);
        const QString key = QStringLiteral("$video-keys");
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1280);
        fixture.insert(QStringLiteral("mediaHeight"), 720);
        fixture.insert(QStringLiteral("mediaDurationMs"), 180000);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), key);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("clip.mp4"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);
        QVERIFY2(video->activeFocusOnTab(),
                 "the video cover is not a Tab stop");
        const auto name = [video] {
            return QQmlProperty(video, QStringLiteral("Accessible.name"),
                                qmlContext(video)).read().toString();
        };
        QCOMPARE(name(), QStringLiteral("Play clip.mp4"));
        MediaPlaybackController *playback = controller.playback();
        playback->rememberVideoPosition(key, 55400, 180000);
        QTRY_COMPARE(name(), QStringLiteral("Resume clip.mp4 from 0:55"));
        playback->markVideoFinished(key);
        QTRY_COMPARE(name(), QStringLiteral("Replay clip.mp4"));

        video->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(video->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Space);
        QTRY_VERIFY2(video->property("playerActive").toBool(),
                     "Space on the focused cover did not start the video");
        QTRY_VERIFY(video->findChild<QQuickItem *>(
                        QStringLiteral("videoControlBar")) != nullptr);
        auto *bar = video->findChild<QQuickItem *>(
            QStringLiteral("videoControlBar"));
        QTRY_VERIFY2(bar->hasActiveFocus(),
                     "a player opened by Space left focus on the hidden "
                     "cover");

        auto *close = bar->findChild<QQuickItem *>(
            QStringLiteral("videoCloseButton"));
        QVERIFY(close != nullptr);
        QVERIFY(close->isVisible());
        close->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(close->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Space);
        QTRY_VERIFY(!video->property("playerActive").toBool());
        QTRY_VERIFY2(video->hasActiveFocus(),
                     "closing the player from the keyboard lost focus");
    }

    void aVideoWhoseFetchCannotStartOffersRetry()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        // Outside demo mode the mock answers every fetch with op id 0; signed
        // in, that is a failure rather than a request waiting for a session.
        mock->setSupportsMediaBridgeForTest(true);
        mock->setLoggedInForTest(true);
        MediaBridge *bridge = controller.mediaBridge();
        QVERIFY(bridge->supported());
        const QString key = QStringLiteral("fixture-video");
        const QString fullKey = QStringLiteral("full:") + key;
        const auto dispatchFailures = [bridge] {
            return bridge->healthSnapshot()
                .value(QStringLiteral("failed")).toLongLong();
        };

        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1280);
        fixture.insert(QStringLiteral("mediaHeight"), 720);
        fixture.insert(QStringLiteral("mediaDurationMs"), 11000);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaSize"), 0);
        fixture.insert(QStringLiteral("mediaKey"), key);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("clip.mp4"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);
        QCoreApplication::processEvents();
        QVERIFY2(bridge->failureCategory(fullKey).isEmpty(),
                 "the cover fetched the payload before Play");

        const auto card = [video] {
            return video->findChild<QQuickItem *>(
                QStringLiteral("videoPlayerCard"));
        };
        const auto checkFailedPanel = [&card]() -> bool {
            QQuickItem *c = card();
            if (!c)
                return false;
            auto *panel = c->findChild<QQuickItem *>(
                QStringLiteral("videoFailedPanel"));
            auto *retry = c->findChild<QQuickItem *>(
                QStringLiteral("videoRetryButton"));
            auto *spinner = c->findChild<QQuickItem *>(
                QStringLiteral("videoCardSpinner"));
            return panel && panel->isVisible() && retry && retry->isVisible()
                && spinner && !spinner->isVisible();
        };

        const qint64 before = dispatchFailures();
        QVERIFY(video->setProperty("playerActive", true));
        QTRY_VERIFY(card() != nullptr);
        QCOMPARE(dispatchFailures() - before, qint64(1));
        QTRY_COMPARE(card()->property("fetchState").toString(),
                     QStringLiteral("failed"));
        QVERIFY(checkFailedPanel());

        QVERIFY(video->setProperty("playerActive", false));
        QTRY_VERIFY(card() == nullptr);
        QVERIFY(!bridge->failureCategory(fullKey).isEmpty());
        const qint64 blocked = dispatchFailures();
        QVERIFY(video->setProperty("playerActive", true));
        QTRY_VERIFY(card() != nullptr);
        QTRY_COMPARE(card()->property("fetchState").toString(),
                     QStringLiteral("failed"));
        QCOMPARE(dispatchFailures() - blocked, qint64(0));
        QVERIFY(checkFailedPanel());

        // 3. Retry dispatches again (and fails again on the mock).
        auto *retry = card()->findChild<QQuickItem *>(
            QStringLiteral("videoRetryButton"));
        QVERIFY(retry != nullptr);
        QVERIFY(QMetaObject::invokeMethod(retry, "clicked"));
        QCOMPARE(dispatchFailures() - blocked, qint64(1));
        QTRY_COMPARE(card()->property("fetchState").toString(),
                     QStringLiteral("failed"));
        QCOMPARE(d.warnings, QStringList{});
    }

    void aFailedThumbnailDoesNotBlockPlay()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setSupportsMediaBridgeForTest(true);
        mock->setLoggedInForTest(true);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isVideo"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 1280);
        fixture.insert(QStringLiteral("mediaHeight"), 720);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaThumbAvailable"), true);
        fixture.insert(QStringLiteral("mediaSize"), 0);
        fixture.insert(QStringLiteral("mediaKey"),
                       QStringLiteral("fixture-video-nothumb"));
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("clip.mp4"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("clip.mp4"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *video = d.root->findChild<QQuickItem *>(
            QStringLiteral("videoMedia"));
        QVERIFY(video != nullptr);
        QCoreApplication::processEvents();
        QVERIFY(video->setProperty("bridgeFailed", true));
        QVERIFY(QMetaObject::invokeMethod(video, "activate"));
        QVERIFY2(video->property("playerActive").toBool(),
                 "the failed thumbnail intercepted Play");
        QTRY_VERIFY(video->findChild<QQuickItem *>(
                        QStringLiteral("videoPlayerCard")) != nullptr);
        auto *retry = video->findChild<QQuickItem *>(
            QStringLiteral("videoThumbRetryButton"));
        QVERIFY(retry != nullptr);
        QVERIFY2(!retry->isVisible(),
                 "the poster retry stays over a playing video");

        // Back on the cover, the retry is the poster's own action: it asks
        // for the poster again (the mock refuses at once, so it fails
        // again) without opening the player.
        QVERIFY(video->setProperty("playerActive", false));
        QVERIFY2(retry->isVisible(),
                 "a failed poster offers no way to retry it");
        QSignalSpy refetched(controller.mediaBridge(),
                             &MediaBridge::mediaFetchFailed);
        QVERIFY(QMetaObject::invokeMethod(retry, "clicked"));
        QTRY_VERIFY(!refetched.isEmpty());
        QCOMPARE(refetched.first().at(0).toString(),
                 QStringLiteral("thumb:fixture-video-nothumb"));
        QVERIFY(!video->property("playerActive").toBool());
        QCOMPARE(d.warnings, QStringList{});
    }

    void audioAndVoiceRowsStayCompact()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isAudio"), true);
        fixture.insert(QStringLiteral("mediaDurationMs"), 4000);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("song.ogg"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("song.ogg"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *audio = d.root->findChild<QQuickItem *>(
            QStringLiteral("audioMedia"));
        QVERIFY(audio != nullptr);
        QVERIFY(audio->implicitHeight() >= 44.0);
        QVERIFY(audio->implicitHeight() < 90.0);
        QCOMPARE(d.warnings, QStringList{});

        QVariantMap voice = fixture;
        voice.insert(QStringLiteral("mediaIsVoice"), true);
        Delegate v;
        QVERIFY(createDelegate(controller, voice, v));
        auto *voiceRow = v.root->findChild<QQuickItem *>(
            QStringLiteral("audioMedia"));
        QVERIFY(voiceRow != nullptr);
        bool voiceLabel = false;
        for (auto *child : voiceRow->findChildren<QQuickItem *>()) {
            if (child->property("text").toString()
                == QStringLiteral("Voice message"))
                voiceLabel = true;
        }
        QVERIFY(voiceLabel);
        QCOMPARE(v.warnings, QStringList{});
    }

    void stickerReservesBoundedTransparentBox()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isSticker"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 512);
        fixture.insert(QStringLiteral("mediaHeight"), 512);
        fixture.insert(QStringLiteral("body"), QStringLiteral("party"));
        fixture.insert(QStringLiteral("mediaFilename"), QStringLiteral("party"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *sticker = d.root->findChild<QQuickItem *>(
            QStringLiteral("stickerMedia"));
        QVERIFY(sticker != nullptr);
        QVERIFY(qAbs(sticker->implicitWidth() - 180.0) < 1.0);
        QVERIFY(qAbs(sticker->implicitHeight() - 180.0) < 1.0);
        QVERIFY(!sticker->metaObject()->className()
                     || sticker->property("color").isValid() == false);
        QCOMPARE(d.warnings, QStringList{});
    }

    void anUnlabelledStickerStillReachesTheAnimatedPath()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isSticker"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 256);
        fixture.insert(QStringLiteral("mediaHeight"), 256);
        fixture.insert(QStringLiteral("body"), QStringLiteral("wave"));
        fixture.insert(QStringLiteral("mediaFilename"), QStringLiteral("wave"));
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$sticker"));
        fixture.insert(QStringLiteral("mediaMimetype"), QString{});

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *sticker = d.root->findChild<QQuickItem *>(
            QStringLiteral("stickerMedia"));
        QVERIFY(sticker != nullptr);
        auto *animated = d.root->findChild<QQuickItem *>(
            QStringLiteral("stickerAnimatedMedia"));
        QVERIFY2(animated != nullptr,
                 "a sticker with no AnimatedImage can never animate");
        QVERIFY(sticker->property("maybeAnimated").isValid());
        QCOMPARE(sticker->property("maybeAnimated").toBool(), true);
        QCOMPARE(animated->property("animating").toBool(), false);
        QCOMPARE(d.warnings, QStringList{});
    }

    void aStickerThatDeclaresAStillFormatDoesNotAskForAnAnimation()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isSticker"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 256);
        fixture.insert(QStringLiteral("mediaHeight"), 256);
        fixture.insert(QStringLiteral("body"), QStringLiteral("still"));
        fixture.insert(QStringLiteral("mediaFilename"), QStringLiteral("still"));
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$still"));
        fixture.insert(QStringLiteral("mediaMimetype"),
                       QStringLiteral("image/png"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *sticker = d.root->findChild<QQuickItem *>(
            QStringLiteral("stickerMedia"));
        QVERIFY(sticker != nullptr);
        QVERIFY2(sticker->property("maybeAnimated").isValid(),
                 "the sticker delegate has no animation policy to test");
        QCOMPARE(sticker->property("maybeAnimated").toBool(), false);
        QCOMPARE(d.warnings, QStringList{});
    }

    void anSvgWithoutASenderThumbnailIsAFileCard()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaMimetype"),
                       QStringLiteral("image/svg+xml"));
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("logo.svg"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("logo.svg"));
        fixture.insert(QStringLiteral("mediaSize"), 2048);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(d.root->findChild<QQuickItem *>(QStringLiteral("fileCard")));
        QVERIFY(!d.root->findChild<QQuickItem *>(QStringLiteral("imageMedia")));
        QCOMPARE(d.warnings, QStringList{});
    }

    void anSvgWithASenderThumbnailShowsItAndActivatingSaves()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaMimetype"),
                       QStringLiteral("image/svg+xml"));
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("logo.svg"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("logo.svg"));
        fixture.insert(QStringLiteral("mediaWidth"), 800);
        fixture.insert(QStringLiteral("mediaHeight"), 600);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaThumbAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));
        fixture.insert(QStringLiteral("mediaUrl"),
                       QUrl(QStringLiteral("https://example.org/logo.svg")));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(!d.root->findChild<QQuickItem *>(QStringLiteral("fileCard")));
        auto *image =
            d.root->findChild<QQuickItem *>(QStringLiteral("imageMedia"));
        QVERIFY(image != nullptr);
        // The mock backend has no media bridge, so this is the HTTP path.
        QVERIFY(image->property("resolvedSource").toString().isEmpty());

        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
QtObject {
    property bool roomEncrypted: false
    property bool isDirectRoom: false
    property real contentY: 0
    property real height: 10000
    property bool speculativeMediaAllowed: true
    property bool stickToBottom: false
    property bool threadContext: false
    property string transientInteractionOwner: ""
    property string hoveredActionsKey: ""
    property string pinnedActionsKey: ""
    property string savedKey: ""
    property string savedName: ""
    property string openedKey: ""
    function stateGroupExpanded(groupId) { return false }
    function toggleStateGroup(groupId) {}
    function saveMedia(mediaKey, filename) {
        savedKey = mediaKey
        savedName = filename
    }
    function openImage(mediaKey, httpUrl) { openedKey = mediaKey }
}
)QML",
                          QUrl());
        QObject *pane = component.create();
        QVERIFY2(pane, qPrintable(component.errorString()));
        pane->setParent(d.root);
        d.root->setProperty("timelineView", QVariant::fromValue(pane));
        QCoreApplication::processEvents();

        QVERIFY(QMetaObject::invokeMethod(image, "activate"));
        QCOMPARE(pane->property("savedKey").toString(),
                 QStringLiteral("$fixture"));
        QCOMPARE(pane->property("savedName").toString(),
                 QStringLiteral("logo.svg"));
        QVERIFY(pane->property("openedKey").toString().isEmpty());
    }

    void fileWithBodyEqualToFilenameSuppressesDuplicate()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isFile"), true);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("report.zip"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("report.zip"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *body = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(!body || !body->isVisible());
        QCOMPARE(d.warnings, QStringList{});

        QVariantMap captioned = fixture;
        captioned.insert(QStringLiteral("body"),
                         QStringLiteral("Here is the Q3 report"));
        Delegate c;
        QVERIFY(createDelegate(controller, captioned, c));
        auto *captionBody = c.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(captionBody != nullptr);
        QVERIFY(captionBody->isVisible());
        QCOMPARE(c.warnings, QStringList{});
    }

    void anEmoteReadsAsAnActionInEveryLayout()
    {
        AppController controller(AppController::MockBackend);
        for (int layout = 0; layout <= 2; ++layout) {
            controller.settings()->setMessageLayout(layout);
            QVariantMap fixture = baseFixture(controller);
            fixture.insert(QStringLiteral("eventType"), 1);
            fixture.insert(QStringLiteral("senderDisplayName"),
                           QStringLiteral("Alice <b>"));
            fixture.insert(QStringLiteral("body"),
                           QStringLiteral("waves hello"));
            fixture.insert(QStringLiteral("showSenderIdentity"), false);
            Delegate d;
            QVERIFY(createDelegate(controller, fixture, d));
            auto *body = d.root->findChild<QQuickItem *>(
                QStringLiteral("messageBody"));
            QVERIFY(body != nullptr);
            QVERIFY(body->isVisible());
            const QString text = body->property("text").toString();
            QVERIFY2(text.contains(QStringLiteral("* Alice &lt;b&gt; ")),
                     qPrintable(QStringLiteral("layout %1: %2")
                                    .arg(layout).arg(text)));
            QVERIFY(text.contains(QStringLiteral("waves hello")));
            QVERIFY(body->property("font").value<QFont>().italic());

            QVariantMap plain = fixture;
            plain.insert(QStringLiteral("eventType"), 0);
            Delegate t;
            QVERIFY(createDelegate(controller, plain, t));
            auto *plainBody = t.root->findChild<QQuickItem *>(
                QStringLiteral("messageBody"));
            QVERIFY(plainBody != nullptr);
            QVERIFY(!plainBody->property("text").toString()
                         .contains(QStringLiteral("* Alice")));
            QVERIFY(!plainBody->property("font").value<QFont>().italic());
        }
        controller.settings()->setMessageLayout(0);
    }

    void anImageCaptionShowsUnderPlainAndEncryptedMedia()
    {
        AppController controller(AppController::MockBackend);
        for (const bool encrypted : {false, true}) {
            QVariantMap fixture = baseFixture(controller);
            fixture.insert(QStringLiteral("isImage"), true);
            fixture.insert(QStringLiteral("isEncrypted"), encrypted);
            fixture.insert(QStringLiteral("isDecrypted"), encrypted);
            fixture.insert(QStringLiteral("mediaWidth"), 800);
            fixture.insert(QStringLiteral("mediaHeight"), 600);
            fixture.insert(QStringLiteral("mediaFilename"),
                           QStringLiteral("IMG_2041.jpg"));
            fixture.insert(QStringLiteral("body"),
                           QStringLiteral("Sunset over the harbour"));
            fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
            fixture.insert(QStringLiteral("mediaKey"),
                           QStringLiteral("$fixture"));
            Delegate d;
            QVERIFY(createDelegate(controller, fixture, d));
            auto *body = d.root->findChild<QQuickItem *>(
                QStringLiteral("messageBody"));
            QVERIFY(body != nullptr);
            QVERIFY2(body->isVisible(),
                     encrypted ? "encrypted caption hidden"
                               : "plain caption hidden");
            QVERIFY(body->property("text").toString()
                        .contains(QStringLiteral("Sunset over the harbour")));
            auto *image = d.root->findChild<QQuickItem *>(
                QStringLiteral("imageMedia"));
            QVERIFY(image != nullptr);
            QVERIFY2(body->mapToScene(QPointF(0, 0)).y()
                         >= image->mapToScene(QPointF(0, image->height())).y()
                             - 1.0,
                     "the caption must sit under the picture");

            QVariantMap echo = fixture;
            echo.insert(QStringLiteral("body"), QStringLiteral("IMG_2041.jpg"));
            Delegate e;
            QVERIFY(createDelegate(controller, echo, e));
            auto *echoBody = e.root->findChild<QQuickItem *>(
                QStringLiteral("messageBody"));
            QVERIFY(!echoBody || !echoBody->isVisible());
        }
    }

    void aFilenameLessImageAndGalleryShowTheirCaptions()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 800);
        fixture.insert(QStringLiteral("mediaHeight"), 600);
        fixture.insert(QStringLiteral("mediaFilename"), QString{});
        fixture.insert(QStringLiteral("body"),
                       QStringLiteral("t104 single caption here"));
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"),
                       QStringLiteral("$fixture"));
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY2(QQmlProperty::read(d.root,
                                     QStringLiteral("mediaCaptionBody"))
                     .toBool(),
                 "a filename-less body is not read as a caption");
        auto *body = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(body != nullptr);
        QVERIFY2(body->isVisible(), "filename-less caption hidden");
        QVERIFY(body->property("text").toString()
                    .contains(QStringLiteral("t104 single caption here")));

        QVariantMap echo = fixture;
        echo.insert(QStringLiteral("mediaFilename"),
                    QStringLiteral("IMG_2041.jpg"));
        echo.insert(QStringLiteral("body"), QStringLiteral("IMG_2041.jpg"));
        Delegate e;
        QVERIFY(createDelegate(controller, echo, e));
        QVERIFY(!QQmlProperty::read(e.root,
                                     QStringLiteral("mediaCaptionBody"))
                      .toBool());
        auto *echoBody = e.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(!echoBody || !echoBody->isVisible());

        QVariantMap gallery = fixture;
        gallery.insert(QStringLiteral("body"),
                       QStringLiteral("t104 caption on image two"));
        gallery.insert(QStringLiteral("galleryItems"), QVariantList{
            galleryItem(QStringLiteral("$fixture"), QStringLiteral("image"),
                        QString{}),
            galleryItem(QStringLiteral("$fixture#item1"),
                        QStringLiteral("image"), QString{}),
        });
        Delegate g;
        QVERIFY(createDelegate(controller, gallery, g));
        QVERIFY2(QQmlProperty::read(g.root,
                                     QStringLiteral("mediaCaptionBody"))
                     .toBool(),
                 "a filename-less gallery caption is not read as a caption");
        auto *galleryBody = g.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY2(galleryBody && galleryBody->isVisible(),
                 "filename-less gallery caption hidden");
        QVERIFY(galleryBody->property("text").toString()
                    .contains(QStringLiteral("t104 caption on image two")));

        QVariantMap file = baseFixture(controller);
        file.insert(QStringLiteral("isFile"), true);
        file.insert(QStringLiteral("mediaFilename"), QString{});
        file.insert(QStringLiteral("body"),
                    QStringLiteral("here is the report"));
        file.insert(QStringLiteral("mediaMimetype"),
                    QStringLiteral("application/pdf"));
        file.insert(QStringLiteral("mediaKey"),
                    QStringLiteral("$fixture"));
        Delegate f;
        QVERIFY(createDelegate(controller, file, f));
        auto *fileBody = f.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY2(fileBody && fileBody->isVisible(),
                 "filename-less file caption hidden");
        QVERIFY(fileBody->property("text").toString()
                    .contains(QStringLiteral("here is the report")));
        auto *fileTitle = f.root->findChild<QQuickItem *>(
            QStringLiteral("fileCardTitle"));
        QVERIFY2(fileTitle && fileTitle->isVisible(), "no file card title");
        QVERIFY2(fileTitle->property("text").toString()
                     != QStringLiteral("here is the report"),
                 qPrintable(QStringLiteral("file card title duplicates the "
                                           "caption: %1")
                                .arg(fileTitle->property("text").toString())));

        QVariantMap audio = baseFixture(controller);
        audio.insert(QStringLiteral("isAudio"), true);
        audio.insert(QStringLiteral("mediaDurationMs"), 4000);
        audio.insert(QStringLiteral("mediaFilename"), QString{});
        audio.insert(QStringLiteral("body"), QStringLiteral("song.mp3"));
        Delegate a;
        QVERIFY(createDelegate(controller, audio, a));
        auto *audioBody = a.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY2(audioBody && audioBody->isVisible(),
                 "filename-less audio caption hidden");
        QVERIFY(audioBody->property("text").toString()
                    .contains(QStringLiteral("song.mp3")));
        auto *audioTitle = a.root->findChild<QQuickItem *>(
            QStringLiteral("audioTitle"));
        QVERIFY2(audioTitle && audioTitle->isVisible(), "no audio title");
        QVERIFY2(audioTitle->property("text").toString()
                     != QStringLiteral("song.mp3"),
                 qPrintable(QStringLiteral("audio title duplicates the "
                                           "caption: %1")
                                .arg(audioTitle->property("text")
                                         .toString())));
    }

    void mediaCaptionsUseTheBodyFontSize_data()
    {
        QTest::addColumn<double>("scale");
        QTest::newRow("default") << 1.0;
        QTest::newRow("largest") << 1.5;
    }

    void mediaCaptionsUseTheBodyFontSize()
    {
        QFETCH(double, scale);
        AppController controller(AppController::MockBackend);

        const auto setScale = [&](Delegate &d) {
            auto *theme = d.engine->singletonInstance<QObject *>(
                QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
            QVERIFY(theme != nullptr);
            QVERIFY(theme->setProperty("textScale", scale));
            for (int i = 0; i < 8; ++i)
                QCoreApplication::processEvents();
        };
        const auto pixelSize = [](QQuickItem *item) {
            return item->property("font").value<QFont>().pixelSize();
        };

        QVariantMap ordinaryFixture = baseFixture(controller);
        ordinaryFixture.insert(QStringLiteral("body"),
                               QStringLiteral("Ordinary message"));
        Delegate ordinary;
        QVERIFY(createDelegate(controller, ordinaryFixture, ordinary));
        auto *ordinaryBody = ordinary.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(ordinaryBody != nullptr && ordinaryBody->isVisible());

        QVariantMap captionFixture = baseFixture(controller);
        captionFixture.insert(QStringLiteral("isImage"), true);
        captionFixture.insert(QStringLiteral("mediaWidth"), 800);
        captionFixture.insert(QStringLiteral("mediaHeight"), 600);
        captionFixture.insert(QStringLiteral("mediaFilename"),
                              QStringLiteral("IMG_2041.jpg"));
        captionFixture.insert(QStringLiteral("body"),
                              QStringLiteral("Sunset over the harbour"));
        captionFixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        captionFixture.insert(QStringLiteral("mediaKey"),
                              QStringLiteral("$fixture"));
        Delegate caption;
        QVERIFY(createDelegate(controller, captionFixture, caption));
        QVERIFY2(QQmlProperty::read(caption.root,
                                     QStringLiteral("mediaCaptionBody"))
                     .toBool(),
                 "probe sanity: the fixture body is not a caption");
        auto *captionBody = caption.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(captionBody != nullptr && captionBody->isVisible());

        setScale(ordinary);
        setScale(caption);

        QCOMPARE(pixelSize(captionBody), pixelSize(ordinaryBody));
        QCOMPARE(caption.warnings, QStringList{});
    }

    void doubleClickOnTheEmptyPartOfABubbleStartsAReply()
    {
        AppController controller(AppController::MockBackend);
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        QVERIFY(loginSpy.wait(kSignalTimeoutMs));
        controller.setCurrentRoomId(QStringLiteral("!general:mock.local"));
        QString id;
        auto *tl = controller.timeline();
        for (int row = 0; row < tl->rowCount() && id.isEmpty(); ++row) {
            const QModelIndex idx = tl->index(row, 0);
            const QString candidate =
                tl->data(idx, TimelineModel::EventIdRole).toString();
            if (!candidate.isEmpty() && !candidate.startsWith(QLatin1String("local:"))
                && !tl->data(idx, TimelineModel::RedactedRole).toBool()
                && !tl->data(idx, TimelineModel::IsVirtualRole).toBool()
                && !tl->messagePermalink(candidate).isEmpty())
                id = candidate;
        }
        QVERIFY2(!id.isEmpty(), "the mock room has no repliable event");

        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("eventId"), id);
        fixture.insert(QStringLiteral("body"), QStringLiteral("hi there"));
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *bubble = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageContentColumn"));
        auto *body = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(bubble && body);
        QVERIFY(body->isVisible());
        const QPointF textPoint =
            body->mapToScene(QPointF(body->width() / 2, body->height() / 2));
        const QPointF emptyPoint = body->mapToScene(
            QPointF(body->width() + 120, body->height() / 2));
        QVERIFY2(bubble->mapFromScene(emptyPoint).x() < bubble->width(),
                 "the probe point must still be inside the bubble");

        QTest::mouseDClick(d.window.get(), Qt::LeftButton, {},
                           textPoint.toPoint());
        QTest::qWait(50);
        QCOMPARE(controller.composer()->replyingToEventId(), QString());

        QTest::mouseDClick(d.window.get(), Qt::LeftButton, {},
                           emptyPoint.toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(controller.composer()->replyingToEventId(),
                                  id, kSignalTimeoutMs);
        controller.composer()->clearReplyTarget();

        QVariantMap gone = fixture;
        gone.insert(QStringLiteral("redacted"), true);
        Delegate g;
        QVERIFY(createDelegate(controller, gone, g));
        auto *goneBody = g.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(goneBody != nullptr);
        QTest::mouseDClick(g.window.get(), Qt::LeftButton, {},
                           goneBody->mapToScene(QPointF(goneBody->width() + 120,
                                                        goneBody->height() / 2))
                               .toPoint());
        QTest::qWait(50);
        QCOMPARE(controller.composer()->replyingToEventId(), QString());

        QVariantMap quoting = fixture;
        quoting.insert(QStringLiteral("replyToEventId"),
                       QStringLiteral("$other"));
        quoting.insert(QStringLiteral("replyToSender"), QStringLiteral("Bob"));
        quoting.insert(QStringLiteral("replyToPreview"),
                       QStringLiteral("earlier words"));
        Delegate q;
        QVERIFY(createDelegate(controller, quoting, q));
        auto *quote = q.root->findChild<QQuickItem *>(
            QStringLiteral("replyNavigationTarget"));
        QVERIFY(quote != nullptr);
        QVERIFY(quote->isVisible());
        QTest::mouseDClick(q.window.get(), Qt::LeftButton, {},
                           quote->mapToScene(QPointF(quote->width() - 6,
                                                     quote->height() / 2))
                               .toPoint());
        QTest::qWait(50);
        QCOMPARE(controller.composer()->replyingToEventId(), QString());

        Delegate b;
        QVERIFY(createDelegate(controller, fixture, b));
        auto *barLoader = b.root->findChild<QQuickItem *>(
            QStringLiteral("messageActionBarLoader"));
        auto *bubbleB = b.root->findChild<QQuickItem *>(
            QStringLiteral("messageContentColumn"));
        QVERIFY(barLoader && bubbleB);
        QVERIFY(QQmlProperty::write(barLoader, QStringLiteral("active"), true));
        QVERIFY(QQmlProperty::write(barLoader, QStringLiteral("visible"), true));
        QTest::qWait(50);
        QVERIFY(barLoader->width() > 0 && barLoader->height() > 0);
        const QPointF barPoint = barLoader->mapToScene(
            QPointF(barLoader->width() / 2, barLoader->height() / 2));
        const QPointF inBubble = bubbleB->mapFromScene(barPoint);
        QVERIFY2(bubbleB->contains(inBubble),
                 "the action bar must overlap the bubble for this to mean anything");
        QTest::mouseDClick(b.window.get(), Qt::LeftButton, {},
                           barPoint.toPoint());
        QTest::qWait(50);
        QCOMPARE(controller.composer()->replyingToEventId(), QString());
    }

    static QString repliableMockEvent(AppController &controller)
    {
        auto *tl = controller.timeline();
        for (int row = 0; row < tl->rowCount(); ++row) {
            const QModelIndex idx = tl->index(row, 0);
            const QString id = tl->data(idx, TimelineModel::EventIdRole).toString();
            if (!id.isEmpty() && !id.startsWith(QLatin1String("local:"))
                && !tl->data(idx, TimelineModel::RedactedRole).toBool()
                && !tl->data(idx, TimelineModel::IsVirtualRole).toBool()
                && !tl->messagePermalink(id).isEmpty())
                return id;
        }
        return {};
    }

    static bool loginToGeneral(AppController &controller)
    {
        QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
        controller.auth()->login(QStringLiteral("https://mock.local"),
                                 QStringLiteral("alice"),
                                 QStringLiteral("unused"));
        if (!loginSpy.wait(kSignalTimeoutMs))
            return false;
        controller.setCurrentRoomId(QStringLiteral("!general:mock.local"));
        return true;
    }

    void doubleClickBesideTheBubbleStartsAReplyInEveryLayout_data()
    {
        QTest::addColumn<int>("layout");
        QTest::addColumn<bool>("direct");
        QTest::addColumn<bool>("own");
        QTest::newRow("modern-room") << 0 << false << false;
        QTest::newRow("modern-dm") << 0 << true << false;
        QTest::newRow("bubbles-public-room") << 1 << false << false;
        QTest::newRow("bubbles-dm") << 1 << true << false;
        QTest::newRow("bubbles-dm-own") << 1 << true << true;
        QTest::newRow("compact-dm") << 2 << true << false;
    }

    void doubleClickBesideTheBubbleStartsAReplyInEveryLayout()
    {
        QFETCH(int, layout);
        QFETCH(bool, direct);
        QFETCH(bool, own);
        AppController controller(AppController::MockBackend);
        QVERIFY(loginToGeneral(controller));
        const QString id = repliableMockEvent(controller);
        QVERIFY2(!id.isEmpty(), "the mock room has no repliable event");
        const int previousLayout = controller.settings()->messageLayout();
        const auto restore = qScopeGuard([&] {
            controller.settings()->setMessageLayout(previousLayout);
        });
        controller.settings()->setMessageLayout(layout);

        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("eventId"), id);
        fixture.insert(QStringLiteral("body"), QStringLiteral("hi there"));
        fixture.insert(QStringLiteral("isOwn"), own);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d,
                               {{QStringLiteral("isDirectRoom"), direct}}));
        QCOMPARE(d.root->property("bubbleMode").toBool(), layout == 1 && direct);
        auto *row = d.root->findChild<QQuickItem *>(
            QStringLiteral("messagePresentationRow"));
        auto *bubble = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageContentColumn"));
        auto *body = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(row && bubble && body && body->isVisible());

        // The empty side of the row: right of the text (or of an others'
        // bubble), left of an own bubble.
        const QPointF bodyInRow = body->mapToItem(row, QPointF(0, body->height() / 2));
        const QPointF bubbleInRow = bubble->mapToItem(row, QPointF(0, 0));
        const qreal gutter = d.root->property("avatarGutterWidth").toReal();
        const qreal x = own ? (gutter + bubbleInRow.x()) / 2
                            : bodyInRow.x() + body->width() + 40;
        QVERIFY2(x > gutter && x < (own ? bubbleInRow.x() : row->width() - 200),
                 qPrintable(QStringLiteral("probe x=%1 outside the empty side")
                                .arg(x)));
        const QPoint probe = row->mapToScene(QPointF(x, bodyInRow.y())).toPoint();
        QTest::mouseDClick(d.window.get(), Qt::LeftButton, {}, probe);
        QTRY_COMPARE_WITH_TIMEOUT(controller.composer()->replyingToEventId(),
                                  id, kSignalTimeoutMs);
        controller.composer()->clearReplyTarget();

        // Not where a reply cannot be sent.
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString room = QStringLiteral("!general:mock.local");
        const auto unmute = qScopeGuard([&] {
            mock->setOwnPermissionsForTest(room, {});
        });
        QVariantMap muted;
        muted.insert(QStringLiteral("ownMembership"), QStringLiteral("joined"));
        muted.insert(QStringLiteral("canSendMessages"), false);
        mock->setOwnPermissionsForTest(room, muted);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.openRoomPermissions()->roomId() == room
                && !controller.openRoomPermissions()->canSendMessages(),
            kSignalTimeoutMs);
        QTest::qWait(400);
        QTest::mouseDClick(d.window.get(), Qt::LeftButton, {}, probe);
        QTest::qWait(50);
        QCOMPARE(controller.composer()->replyingToEventId(), QString());
    }

    void aReadOnlyRoomOffersNoReplyOrThreadInEveryLayout_data()
    {
        QTest::addColumn<int>("layout");
        QTest::addColumn<QString>("route");
        const char *layouts[] = { "modern", "bubbles", "compact" };
        for (int layout = 0; layout < 3; ++layout) {
            for (const char *route : { "hover", "menu", "keys", "entry", "doubleclick" }) {
                QTest::newRow(qPrintable(QStringLiteral("%1-%2")
                                             .arg(QLatin1String(layouts[layout]),
                                                  QLatin1String(route))))
                    << layout << QString::fromLatin1(route);
            }
        }
    }

    void aReadOnlyRoomOffersNoReplyOrThreadInEveryLayout()
    {
        QFETCH(int, layout);
        QFETCH(QString, route);
        AppController controller(AppController::MockBackend);
        QVERIFY(loginToGeneral(controller));
        QVERIFY(controller.thread()->property("supported").toBool());
        const QString id = repliableMockEvent(controller);
        QVERIFY2(!id.isEmpty(), "the mock room has no repliable event");
        const int previousLayout = controller.settings()->messageLayout();
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        const QString room = QStringLiteral("!general:mock.local");
        const auto restore = qScopeGuard([&] {
            controller.settings()->setMessageLayout(previousLayout);
            mock->setOwnPermissionsForTest(room, {});
        });
        controller.settings()->setMessageLayout(layout);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("eventId"), id);
        fixture.insert(QStringLiteral("body"), QStringLiteral("hi there"));

        const auto reset = [&] {
            controller.composer()->clearReplyTarget();
            controller.thread()->close();
            QTRY_VERIFY(!controller.thread()->property("active").toBool());
        };
        const auto replied = [&](bool expected) {
            if (expected) {
                QTRY_COMPARE_WITH_TIMEOUT(controller.composer()->replyingToEventId(),
                                          id, kSignalTimeoutMs);
            } else {
                QTest::qWait(200);
                QCOMPARE(controller.composer()->replyingToEventId(), QString());
            }
        };
        const auto threaded = [&](bool expected) {
            if (expected) {
                QTRY_VERIFY_WITH_TIMEOUT(controller.thread()->property("active").toBool(),
                                         kSignalTimeoutMs);
            } else {
                QTest::qWait(200);
                QVERIFY(!controller.thread()->property("active").toBool());
            }
        };
        const auto check = [&](bool canPost) {
            Delegate d;
            const QVariantMap initial = route == QLatin1String("doubleclick")
                ? QVariantMap{{QStringLiteral("isDirectRoom"), true}} : QVariantMap{};
            QVERIFY(createDelegate(controller, fixture, d, initial));

            if (route == QLatin1String("hover")) {
                auto *loader = d.root->findChild<QQuickItem *>(
                    QStringLiteral("messageActionBarLoader"));
                QVERIFY(loader);
                QVERIFY(QQmlProperty::write(loader, QStringLiteral("active"), true));
                QVERIFY(QQmlProperty::write(loader, QStringLiteral("visible"), true));
                QTest::qWait(50);
                auto *reply = d.root->findChild<QQuickItem *>(
                    QStringLiteral("messageReplyButton"));
                auto *thread = d.root->findChild<QQuickItem *>(
                    QStringLiteral("messageThreadReplyButton"));
                QVERIFY(reply && thread);
                QCOMPARE(reply->isVisible(), canPost);
                QCOMPARE(thread->isVisible(), canPost);
            } else if (route == QLatin1String("menu") || route == QLatin1String("keys")) {
                for (const auto key : { Qt::Key_R, Qt::Key_T }) {
                    QMetaObject::invokeMethod(d.root, "openContextMenu",
                                              Q_ARG(QVariant, 10), Q_ARG(QVariant, 10),
                                              Q_ARG(QVariant, false));
                    auto *menu = d.root->findChild<QObject *>(
                        QStringLiteral("messageContextMenu"));
                    QVERIFY(menu);
                    QTRY_VERIFY(menu->property("opened").toBool());
                    if (route == QLatin1String("menu")) {
                        auto *item = menu->findChild<QObject *>(QLatin1String(
                            key == Qt::Key_R ? "replyMenuItem" : "replyInThreadMenuItem"));
                        QVERIFY(item);
                        QCOMPARE(item->property("visible").toBool(), canPost);
                        QMetaObject::invokeMethod(menu, "close");
                    } else {
                        QTest::keyClick(d.window.get(), key);
                        if (key == Qt::Key_R)
                            replied(canPost);
                        else
                            threaded(canPost);
                        if (QTest::currentTestFailed())
                            return;
                        QMetaObject::invokeMethod(menu, "close");
                    }
                    QTRY_VERIFY(!menu->property("opened").toBool());
                    reset();
                }
            } else if (route == QLatin1String("entry")) {
                QMetaObject::invokeMethod(d.root, "beginReply", Q_ARG(QVariant, id));
                replied(canPost);
                if (QTest::currentTestFailed())
                    return;
                reset();
                QMetaObject::invokeMethod(d.root, "replyInThread", Q_ARG(QVariant, id));
                threaded(canPost);
                if (QTest::currentTestFailed())
                    return;
                reset();
            } else {
                // The geometry doubleClickBesideTheBubbleStartsAReplyInEveryLayout uses.
                auto *row = d.root->findChild<QQuickItem *>(
                    QStringLiteral("messagePresentationRow"));
                auto *body = d.root->findChild<QQuickItem *>(QStringLiteral("messageBody"));
                QVERIFY(row && body && body->isVisible());
                const QPointF bodyInRow = body->mapToItem(row, QPointF(0, body->height() / 2));
                const qreal x = bodyInRow.x() + body->width() + 40;
                QVERIFY(x < row->width() - 200);
                const QPoint probe = row->mapToScene(QPointF(x, bodyInRow.y())).toPoint();
                QTest::mouseDClick(d.window.get(), Qt::LeftButton, {}, probe);
                replied(canPost);
                if (QTest::currentTestFailed())
                    return;
                reset();
            }
        };

        check(true);
        if (QTest::currentTestFailed())
            return;
        QVariantMap muted;
        muted.insert(QStringLiteral("ownMembership"), QStringLiteral("joined"));
        muted.insert(QStringLiteral("canSendMessages"), false);
        mock->setOwnPermissionsForTest(room, muted);
        QTRY_VERIFY_WITH_TIMEOUT(
            controller.openRoomPermissions()->roomId() == room
                && !controller.openRoomPermissions()->canSendMessages(),
            kSignalTimeoutMs);
        QTest::qWait(400);
        check(false);
        if (QTest::currentTestFailed())
            return;
        mock->setOwnPermissionsForTest(room, {});
        QTRY_VERIFY_WITH_TIMEOUT(controller.openRoomPermissions()->canSendMessages(),
                                 kSignalTimeoutMs);
        check(true);
    }

    void pollReplyActionSendsRelationToPollStart()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(loginToGeneral(controller));
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock);

        const QString room = QStringLiteral("!general:mock.local");
        mock->createPoll(room, {}, QStringLiteral("Lunch?"),
                         { QStringLiteral("Pizza"), QStringLiteral("Salad") },
                         {}, true, 1);
        auto *timeline = controller.timeline();
        QString pollId;
        for (int row = 0; row < timeline->rowCount(); ++row) {
            const QModelIndex index = timeline->index(row, 0);
            if (timeline->data(index, TimelineModel::IsPollRole).toBool())
                pollId = timeline->data(index, TimelineModel::EventIdRole).toString();
        }
        QVERIFY(!pollId.isEmpty());

        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("eventId"), pollId);
        fixture.insert(QStringLiteral("body"), QStringLiteral("Lunch?"));
        fixture.insert(QStringLiteral("isPoll"), true);
        fixture.insert(QStringLiteral("pollQuestion"), QStringLiteral("Lunch?"));
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));

        auto *barLoader = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageActionBarLoader"));
        QVERIFY(barLoader);
        QVERIFY(QQmlProperty::write(barLoader, QStringLiteral("active"), true));
        QVERIFY(QQmlProperty::write(barLoader, QStringLiteral("visible"), true));
        auto *reply = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageReplyButton"));
        QTRY_VERIFY(reply && reply->isVisible());
        QVERIFY(reply->isEnabled());

        QVERIFY(QMetaObject::invokeMethod(d.root, "beginReply",
                                          Q_ARG(QVariant, pollId)));
        QTRY_COMPARE(controller.composer()->replyingToEventId(), pollId);
        const int previousRows = timeline->rowCount();
        controller.composer()->setText(QStringLiteral("Pizza"));
        controller.composer()->send();

        QTRY_VERIFY(timeline->rowCount() > previousRows);
        QString sentReplyTo;
        for (int row = 0; row < timeline->rowCount(); ++row) {
            const QModelIndex index = timeline->index(row, 0);
            if (timeline->data(index, TimelineModel::ReplyToEventIdRole).toString()
                == pollId) {
                sentReplyTo = timeline->data(index, TimelineModel::ReplyToEventIdRole)
                                  .toString();
            }
        }
        QCOMPARE(sentReplyTo, pollId);
    }

    void doubleClickOnAHuggingBubblesEdgePixelStartsAReply()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(loginToGeneral(controller));
        const QString id = repliableMockEvent(controller);
        QVERIFY(!id.isEmpty());
        const int previousLayout = controller.settings()->messageLayout();
        const auto restore = qScopeGuard([&] {
            controller.settings()->setMessageLayout(previousLayout);
        });
        controller.settings()->setMessageLayout(1);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("eventId"), id);
        fixture.insert(QStringLiteral("body"), QStringLiteral("hi there"));
        fixture.insert(QStringLiteral("isOwn"), false);
        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d,
                               {{QStringLiteral("isDirectRoom"), true}}));
        auto *bubble = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageContentColumn"));
        QVERIFY(bubble);
        QPointF edge;
        QVERIFY(testsupport::settledScenePoint(d.window.get(), bubble, &edge, QPointF(1, 0.5)));
        const QPoint probe(qCeil(edge.x()), qRound(edge.y()));
        QTest::mouseDClick(d.window.get(), Qt::LeftButton, {}, probe);
        QTRY_COMPARE_WITH_TIMEOUT(controller.composer()->replyingToEventId(),
                                  id, kSignalTimeoutMs);
    }

    void messageMenuLetterKeysRunTheirItems()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setSupportsMediaBridgeForTest(true);
        QVERIFY(loginToGeneral(controller));
        const QString id = repliableMockEvent(controller);
        QVERIFY2(!id.isEmpty(), "the mock room has no event to act on");
        QVariantMap image = baseFixture(controller);
        image.insert(QStringLiteral("eventId"), id);
        image.insert(QStringLiteral("isImage"), true);
        image.insert(QStringLiteral("mediaFilename"), QStringLiteral("cat.png"));
        image.insert(QStringLiteral("mediaSourceAvailable"), true);
        image.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));

        const auto openMenu = [&](Delegate &d) -> QObject * {
            QMetaObject::invokeMethod(d.root, "openContextMenu",
                                      Q_ARG(QVariant, 10), Q_ARG(QVariant, 10),
                                      Q_ARG(QVariant, false));
            auto *menu = d.root->findChild<QObject *>(
                QStringLiteral("messageContextMenu"));
            for (int waited = 0; menu && !menu->property("opened").toBool()
                                 && waited < kSignalTimeoutMs; waited += 20)
                QTest::qWait(20);
            return menu && menu->property("opened").toBool() ? menu : nullptr;
        };

        Delegate f;
        QVERIFY(createDelegate(controller, image, f));
        QObject *menu = openMenu(f);
        QVERIFY(menu != nullptr);
        QCOMPARE(menu->findChild<QObject *>(QStringLiteral("forwardMessageMenuItem"))
                     ->property("accel").toString(), QStringLiteral("F"));
        QCOMPARE(menu->findChild<QObject *>(QStringLiteral("copyImageMenuItem"))
                     ->property("accel").toString(), QStringLiteral("C"));
        QSignalSpy copies(&controller, &AppController::copyImageFinished);
        QTest::keyClick(f.window.get(), Qt::Key_F);
        QTRY_COMPARE_WITH_TIMEOUT(controller.forward()->sourceEventId(), id,
                                  kSignalTimeoutMs);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QCOMPARE(copies.count(), 0);
        controller.forward()->cancel();

        Delegate c;
        QVERIFY(createDelegate(controller, image, c));
        menu = openMenu(c);
        QVERIFY(menu != nullptr);
        QTest::keyClick(c.window.get(), Qt::Key_C);
        QTRY_COMPARE_WITH_TIMEOUT(copies.count(), 1, kSignalTimeoutMs);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QCOMPARE(controller.forward()->sourceEventId(), QString());

        // V: View source (S is Save message's key).
        Delegate v;
        QVERIFY(createDelegate(controller, image, v));
        menu = openMenu(v);
        QVERIFY(menu != nullptr);
        QCOMPARE(menu->findChild<QObject *>(QStringLiteral("viewSourceMenuItem"))
                     ->property("accel").toString(), QStringLiteral("V"));
        QCOMPARE(menu->findChild<QObject *>(QStringLiteral("saveMessageMenuItem"))
                     ->property("accel").toString(), QStringLiteral("S"));
        QTest::keyClick(v.window.get(), Qt::Key_V);
        QTRY_VERIFY_WITH_TIMEOUT(
            v.root->property("eventSourceDialogItem").value<QObject *>() != nullptr,
            kSignalTimeoutMs);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QCOMPARE(copies.count(), 1);

        Delegate i;
        QVERIFY(createDelegate(controller, image, i));
        menu = openMenu(i);
        QVERIFY(menu != nullptr);
        QCOMPARE(menu->findChild<QObject *>(QStringLiteral("viewDetailsMenuItem"))
                     ->property("accel").toString(), QStringLiteral("I"));
        QTest::keyClick(i.window.get(), Qt::Key_I);
        QTRY_VERIFY_WITH_TIMEOUT(
            i.root->property("detailsDialogItem").value<QObject *>() != nullptr,
            kSignalTimeoutMs);
        QTRY_VERIFY(!menu->property("opened").toBool());

        // C on a row with no image does nothing and leaves the menu open.
        QVariantMap text = baseFixture(controller);
        text.insert(QStringLiteral("eventId"), id);
        text.insert(QStringLiteral("body"), QStringLiteral("words"));
        Delegate t;
        QVERIFY(createDelegate(controller, text, t));
        menu = openMenu(t);
        QVERIFY(menu != nullptr);
        QTest::keyClick(t.window.get(), Qt::Key_C);
        QTest::qWait(100);
        QCOMPARE(copies.count(), 1);
        QVERIFY(menu->property("opened").toBool());

        // U copies the sender's user ID.
        QGuiApplication::clipboard()->setText(QStringLiteral("before"));
        auto *userId = menu->findChild<QObject *>(QStringLiteral("copyUserIdMenuItem"));
        QVERIFY(userId != nullptr);
        QVERIFY(userId->property("visible").toBool());
        QCOMPARE(userId->property("accel").toString(), QStringLiteral("U"));
        QTest::keyClick(t.window.get(), Qt::Key_U);
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),
                     QStringLiteral("@fixture:mock.local"));
        QTRY_VERIFY(!menu->property("opened").toBool());

        // Not on your own message, where View profile is hidden too.
        QVariantMap mine = text;
        mine.insert(QStringLiteral("isOwn"), true);
        Delegate o;
        QVERIFY(createDelegate(controller, mine, o));
        menu = openMenu(o);
        QVERIFY(menu != nullptr);
        QVERIFY(!menu->findChild<QObject *>(QStringLiteral("copyUserIdMenuItem"))
                     ->property("visible").toBool());
        QVERIFY(!menu->findChild<QObject *>(QStringLiteral("viewProfileMenuItem"))
                     ->property("visible").toBool());
        QMetaObject::invokeMethod(menu, "close");
        QTRY_VERIFY(!menu->property("opened").toBool());

        // A rebound key is what the menu shows and answers.
        auto *shortcuts = controller.shortcuts();
        const auto unbind = qScopeGuard([&] {
            shortcuts->resetToDefault(QStringLiteral("menu.forward"));
        });
        QCOMPARE(shortcuts->setBinding(QStringLiteral("menu.forward"), QStringLiteral("W")),
                 QString());
        Delegate w;
        QVERIFY(createDelegate(controller, image, w));
        menu = openMenu(w);
        QVERIFY(menu != nullptr);
        QCOMPARE(menu->findChild<QObject *>(QStringLiteral("forwardMessageMenuItem"))
                     ->property("accel").toString(), QStringLiteral("W"));
        QTest::keyClick(w.window.get(), Qt::Key_F);
        QTest::qWait(100);
        QCOMPARE(controller.forward()->sourceEventId(), QString());
        QTest::keyClick(w.window.get(), Qt::Key_W);
        QTRY_COMPARE_WITH_TIMEOUT(controller.forward()->sourceEventId(), id,
                                  kSignalTimeoutMs);
        controller.forward()->cancel();
    }

    void timelineImageCopyShowsCopiedNotice()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setSupportsMediaBridgeForTest(true);
        QVERIFY(loginToGeneral(controller));
        const QString id = repliableMockEvent(controller);
        QVERIFY(!id.isEmpty());
        const QString mxc = QStringLiteral("mxc://mock.local/timeline-copy");
        QImage pixels(8, 8, QImage::Format_ARGB32);
        pixels.fill(Qt::red);
        QByteArray png;
        QBuffer buffer(&png);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(pixels.save(&buffer, "PNG"));
        mock->setAvatarBytesForTest(mxc, png, QStringLiteral("image/png"));

        QVariantMap image = baseFixture(controller);
        image.insert(QStringLiteral("eventId"), id);
        image.insert(QStringLiteral("isImage"), true);
        image.insert(QStringLiteral("mediaFilename"), QStringLiteral("cat.png"));
        image.insert(QStringLiteral("mediaSourceAvailable"), true);
        image.insert(QStringLiteral("mediaKey"), mxc);
        Delegate d;
        QVERIFY(createDelegate(controller, image, d));
        QMetaObject::invokeMethod(d.root, "openContextMenu",
                                  Q_ARG(QVariant, 10), Q_ARG(QVariant, 10),
                                  Q_ARG(QVariant, false));
        auto *menu = d.root->findChild<QObject *>(
            QStringLiteral("messageContextMenu"));
        QVERIFY(menu != nullptr);
        for (int waited = 0; !menu->property("opened").toBool()
             && waited < kSignalTimeoutMs; waited += 20)
            QTest::qWait(20);
        QVERIFY(menu->property("opened").toBool());

        QSignalSpy notices(&controller, &AppController::noticeReported);
        QSignalSpy copies(&controller, &AppController::copyImageFinished);
        QGuiApplication::clipboard()->setText(QStringLiteral("untouched"));
        QTest::keyClick(d.window.get(), Qt::Key_C);
        QTRY_COMPARE_WITH_TIMEOUT(copies.count(), 1, kSignalTimeoutMs);
        QVERIFY(copies.at(0).at(0).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(notices.count(), 1, kSignalTimeoutMs);
        QCOMPARE(notices.at(0).at(0).toString(), QStringLiteral("Copied"));
        const QMimeData *clip = QGuiApplication::clipboard()->mimeData();
        QVERIFY(clip);
        QCOMPARE(clip->data(QStringLiteral("image/png")), png);
    }

    void timelineImageCopyShowsItsFailureNotice()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setSupportsMediaBridgeForTest(true);
        const QString mxc = QStringLiteral("mxc://mock.local/timeline-copy-fail");
        mock->setAvatarBytesForTest(
            mxc, QByteArray("<svg xmlns=\"http://www.w3.org/2000/svg\"/>"),
            QStringLiteral("image/png"));

        QVariantMap image = baseFixture(controller);
        image.insert(QStringLiteral("isImage"), true);
        image.insert(QStringLiteral("mediaFilename"), QStringLiteral("cat.png"));
        image.insert(QStringLiteral("mediaSourceAvailable"), true);
        image.insert(QStringLiteral("mediaKey"), mxc);
        Delegate d;
        QVERIFY(createDelegate(controller, image, d));

        QSignalSpy notices(&controller, &AppController::noticeReported);
        QSignalSpy copies(&controller, &AppController::copyImageFinished);
        QVERIFY(QMetaObject::invokeMethod(d.root, "startImageCopy"));
        QTRY_COMPARE_WITH_TIMEOUT(copies.count(), 1, kSignalTimeoutMs);
        QVERIFY(!copies.at(0).at(0).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(notices.count(), 1, kSignalTimeoutMs);
        QCOMPARE(notices.at(0).at(0).toString(),
                 QStringLiteral("This isn't a copyable image."));
    }

    void aStaleTimelineCopyCompletionShowsNoNotice()
    {
        AppController controller(AppController::MockBackend);
        auto *mock = controller.findChild<MockMatrixClient *>();
        QVERIFY(mock != nullptr);
        mock->setSupportsMediaBridgeForTest(true);
        const QString mxc = QStringLiteral("mxc://mock.local/timeline-copy-stale");
        QImage pixels(8, 8, QImage::Format_ARGB32);
        pixels.fill(Qt::green);
        QByteArray png;
        QBuffer buffer(&png);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(pixels.save(&buffer, "PNG"));
        mock->setAvatarBytesForTest(mxc, png, QStringLiteral("image/png"));

        QVariantMap image = baseFixture(controller);
        image.insert(QStringLiteral("isImage"), true);
        image.insert(QStringLiteral("mediaFilename"), QStringLiteral("cat.png"));
        image.insert(QStringLiteral("mediaSourceAvailable"), true);
        image.insert(QStringLiteral("mediaKey"), mxc);
        Delegate d;
        QVERIFY(createDelegate(controller, image, d));

        QSignalSpy notices(&controller, &AppController::noticeReported);
        QVERIFY(QMetaObject::invokeMethod(d.root, "startImageCopy"));
        const quint64 pending =
            d.root->property("pendingCopyRequestId").toULongLong();
        const int before = notices.count();
        QVERIFY(QMetaObject::invokeMethod(
            &controller, "copyImageFinished", Q_ARG(bool, true),
            Q_ARG(QString, QString()), Q_ARG(quint64, pending + 999)));
        QCOMPARE(notices.count(), before);
        QVERIFY(QMetaObject::invokeMethod(d.root, "startImageCopy"));
        QTRY_COMPARE_WITH_TIMEOUT(notices.count(), before + 1, kSignalTimeoutMs);
        QCOMPARE(notices.at(before).at(0).toString(), QStringLiteral("Copied"));
    }

    void formattedBodyRendersInsteadOfRawMarkdown()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("body"),
                       QStringLiteral(
                           "[@bob:example.org](https://matrix.to/#/@bob:example.org) hi"));
        fixture.insert(QStringLiteral("formattedBody"),
                       QStringLiteral(
                           "<a href=\"mention:@bob:example.org\">@bob</a> hi"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *body = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(body != nullptr);
        const QString shown = body->property("text").toString();
        QVERIFY(shown.contains(QStringLiteral("@bob")));
        QVERIFY(shown.contains(QStringLiteral("mention:@bob:example.org")));
        QVERIFY(!shown.contains(QStringLiteral("](")));
        QCOMPARE(d.warnings, QStringList{});
    }

    void decryptingSkeletonOnlyForRecoverableFailures()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isEncrypted"), true);
        fixture.insert(QStringLiteral("undecryptable"), true);
        fixture.insert(QStringLiteral("errorKind"), QString{});
        fixture.insert(QStringLiteral("body"),
                       QStringLiteral("[unable to decrypt yet]"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *skeleton = d.root->findChild<QQuickItem *>(
            QStringLiteral("decryptingSkeleton"));
        QVERIFY(skeleton != nullptr);
        QVERIFY(skeleton->isVisible());
        QVERIFY(skeleton->implicitHeight() > 0.0);
        auto *body = d.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(body != nullptr);
        QVERIFY(!body->isVisible());
        QCOMPARE(d.warnings, QStringList{});

        QVariantMap withheld = fixture;
        withheld.insert(QStringLiteral("errorKind"),
                        QStringLiteral("withheld"));
        Delegate w;
        QVERIFY(createDelegate(controller, withheld, w));
        QVERIFY(!w.root->findChild<QQuickItem *>(
            QStringLiteral("decryptingSkeleton")));
        auto *staticBody = w.root->findChild<QQuickItem *>(
            QStringLiteral("messageBody"));
        QVERIFY(staticBody != nullptr);
        QVERIFY(staticBody->isVisible());
        QCOMPARE(w.warnings, QStringList{});
    }

    void senderTrustFailuresHaveTheirOwnCopy()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isEncrypted"), true);
        fixture.insert(QStringLiteral("undecryptable"), true);
        fixture.insert(QStringLiteral("body"),
                       QStringLiteral("[unable to decrypt yet]"));

        const auto load = [&](const QString &kind, Delegate &d) {
            QVariantMap f = fixture;
            f.insert(QStringLiteral("errorKind"), kind);
            return createDelegate(controller, f, d);
        };

        Delegate unverified;
        QVERIFY(load(QStringLiteral("sender_unverified_device"), unverified));
        const QString unverifiedText = utdLabelText(unverified.root);
        QCOMPARE(unverifiedText,
                 QStringLiteral("Lightning's policy couldn't verify the "
                                "sender's session"));
        QVERIFY(!unverified.root->findChild<QQuickItem *>(
            QStringLiteral("decryptingSkeleton")));
        QCOMPARE(unverified.warnings, QStringList{});

        Delegate changed;
        QVERIFY(load(QStringLiteral("sender_identity_changed"), changed));
        const QString changedText = utdLabelText(changed.root);
        QCOMPARE(changedText,
                 QStringLiteral("Lightning's policy rejected the sender's "
                                "changed identity"));
        QVERIFY(changedText != unverifiedText);
        QVERIFY(!changed.root->findChild<QQuickItem *>(
            QStringLiteral("decryptingSkeleton")));
        QCOMPARE(changed.warnings, QStringList{});

        Delegate membership;
        QVERIFY(load(QStringLiteral("membership"), membership));
        QCOMPARE(utdLabelText(membership.root),
                 QStringLiteral("Sent before you joined"));
        QVERIFY(!membership.root->findChild<QQuickItem *>(
            QStringLiteral("decryptingSkeleton")));

        Delegate withheld;
        QVERIFY(load(QStringLiteral("withheld"), withheld));
        QCOMPARE(utdLabelText(withheld.root),
                 QStringLiteral("Key withheld by sender"));
        QVERIFY(!withheld.root->findChild<QQuickItem *>(
            QStringLiteral("decryptingSkeleton")));

        Delegate noKey;
        QVERIFY(load(QString{}, noKey));
        QCOMPARE(utdLabelText(noKey.root),
                 QStringLiteral("Waiting for keys…"));
        QVERIFY(noKey.root->findChild<QQuickItem *>(
            QStringLiteral("decryptingSkeleton")));

        for (const QString &text : {unverifiedText, changedText}) {
            QVERIFY(!text.contains(QStringLiteral("recover"),
                                   Qt::CaseInsensitive));
            QVERIFY(!text.contains(QStringLiteral("restore"),
                                   Qt::CaseInsensitive));
            QVERIFY(!text.contains(QStringLiteral("will"),
                                   Qt::CaseInsensitive));
        }
    }

    void decryptingSkeletonStopsShimmeringWhenKeysNeverCome()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isEncrypted"), true);
        fixture.insert(QStringLiteral("undecryptable"), true);
        fixture.insert(QStringLiteral("errorKind"), QString{});
        fixture.insert(QStringLiteral("body"),
                       QStringLiteral("[unable to decrypt yet]"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY(QQmlProperty::write(d.root, QStringLiteral("rowOnScreen"), true));
        auto *column = d.root->findChild<QQuickItem *>(
            QStringLiteral("decryptingSkeleton"));
        QVERIFY(column != nullptr);
        QList<QQuickItem *> bars;
        for (QQuickItem *child : column->childItems()) {
            if (child->property("animating").isValid())
                bars << child;
        }
        QCOMPARE(bars.size(), 2);
        for (QQuickItem *bar : bars)
            QVERIFY(bar->property("animating").toBool());

        QVERIFY(QQmlProperty::write(column, QStringLiteral("shimmerMs"), 50));
        for (QQuickItem *bar : bars)
            QTRY_VERIFY_WITH_TIMEOUT(!bar->property("animating").toBool(), 2000);
        for (QQuickItem *bar : bars)
            QVERIFY(bar->isVisible());
        QCOMPARE(d.warnings, QStringList{});
    }

    void skeletonPrimitiveAnimatesOnlyWhenEligible()
    {
        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this,
                [&warnings](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        warnings << e.toString();
                });
        QSignalSpy createdSpy(&engine, &QQmlApplicationEngine::objectCreated);
        engine.loadFromModule(QStringLiteral("MatrixClient"),
                              QStringLiteral("Skeleton"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        auto *skeleton = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(skeleton != nullptr);
        QQuickWindow window;
        window.resize(300, 80);
        skeleton->setParentItem(window.contentItem());
        skeleton->setSize(QSizeF(220, 40));
        window.show();
        QCoreApplication::processEvents();

        QVERIFY(skeleton->property("animating").toBool());

        skeleton->setProperty("active", false);
        QVERIFY(!skeleton->property("animating").toBool());
        skeleton->setProperty("active", true);
        QVERIFY(skeleton->property("animating").toBool());

        auto *theme = engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        QVERIFY(theme != nullptr);
        theme->setProperty("reducedMotion", true);
        QVERIFY(!skeleton->property("animating").toBool());
        theme->setProperty("reducedMotion", false);
        QVERIFY(skeleton->property("animating").toBool());

        skeleton->setProperty("circle", true);
        QCOMPARE(skeleton->property("radius").toReal(), 20.0);
        QCOMPARE(warnings, QStringList{});
    }

    void hidingAnImageKeepsItsExactReservedGeometry()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 800);
        fixture.insert(QStringLiteral("mediaHeight"), 600);
        fixture.insert(QStringLiteral("mediaFilename"),
                       QStringLiteral("photo.jpg"));
        fixture.insert(QStringLiteral("body"), QStringLiteral("photo.jpg"));
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        auto *skeleton =
            d.root->findChild<QQuickItem *>(QStringLiteral("imageSkeleton"));
        QVERIFY(skeleton != nullptr);
        const qreal boxWidth = skeleton->width();
        const qreal boxHeight = skeleton->height();
        QVERIFY(qAbs(boxWidth - 360.0) < 1.0);
        QVERIFY(qAbs(boxHeight - 270.0) < 1.0);
        const qreal rowHeight = d.root->height();
        QVERIFY(rowHeight > 0);
        QVERIFY(d.root->findChild<QQuickItem *>(
                    QStringLiteral("mediaHiddenPlaceholder")) == nullptr);

        controller.mediaVisibility()->hide(QStringLiteral("$fixture"));
        QCoreApplication::processEvents();
        d.root->polish();
        QCoreApplication::processEvents();

        QCOMPARE(d.root->property("mediaHidden").toBool(), true);
        auto *placeholder = d.root->findChild<QQuickItem *>(
            QStringLiteral("mediaHiddenPlaceholder"));
        QVERIFY2(placeholder != nullptr,
                 "hiding produced no placeholder, so the media box is empty");
        QVERIFY(placeholder->isVisible());
        QVERIFY2(qAbs(placeholder->width() - boxWidth) < 1.0,
                 qPrintable(QStringLiteral("placeholder is %1 wide, box was %2")
                                .arg(placeholder->width()).arg(boxWidth)));
        QVERIFY2(qAbs(placeholder->height() - boxHeight) < 1.0,
                 qPrintable(QStringLiteral("placeholder is %1 tall, box was %2")
                                .arg(placeholder->height()).arg(boxHeight)));
        QVERIFY2(qAbs(d.root->height() - rowHeight) < 1.0,
                 qPrintable(QStringLiteral("the row changed height from %1 to "
                                           "%2, so the timeline jumped")
                                .arg(rowHeight).arg(d.root->height())));
        QVERIFY(!skeleton->isVisible());
        auto *label = d.root->findChild<QQuickItem *>(
            QStringLiteral("mediaShowImageLabel"));
        QVERIFY(label != nullptr);
        QCOMPARE(label->property("text").toString(), QStringLiteral("Show image"));
        QCOMPARE(d.warnings, QStringList{});
    }

    void revealingAnImageRestoresTheNormalMediaPath()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 640);
        fixture.insert(QStringLiteral("mediaHeight"), 480);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        controller.mediaVisibility()->hide(QStringLiteral("$fixture"));
        QCoreApplication::processEvents();
        QCOMPARE(d.root->property("mediaHidden").toBool(), true);

        controller.mediaVisibility()->show(QStringLiteral("$fixture"));
        QCoreApplication::processEvents();
        d.root->polish();
        QCoreApplication::processEvents();
        QCOMPARE(d.root->property("mediaHidden").toBool(), false);
        auto *stale = d.root->findChild<QQuickItem *>(
            QStringLiteral("mediaHiddenPlaceholder"));
        QVERIFY2(stale == nullptr || !stale->isVisible(),
                 "the placeholder outlived the reveal and still covers the "
                 "image");
        auto *skeleton =
            d.root->findChild<QQuickItem *>(QStringLiteral("imageSkeleton"));
        QVERIFY(skeleton != nullptr);
        QVERIFY2(skeleton->isVisible(),
                 "revealing did not put the row back on the ordinary media "
                 "path");
        QCOMPARE(d.warnings, QStringList{});
    }

    void aRebuiltRowComesBackHidden()
    {
        AppController controller(AppController::MockBackend);
        controller.mediaVisibility()->hide(QStringLiteral("$fixture"));

        QVariantMap fixture = baseFixture(controller);
        fixture.insert(QStringLiteral("isImage"), true);
        fixture.insert(QStringLiteral("mediaWidth"), 400);
        fixture.insert(QStringLiteral("mediaHeight"), 400);
        fixture.insert(QStringLiteral("mediaSourceAvailable"), true);
        fixture.insert(QStringLiteral("mediaKey"), QStringLiteral("$fixture"));

        Delegate d;
        QVERIFY(createDelegate(controller, fixture, d));
        QVERIFY2(d.root->property("mediaHidden").toBool(),
                 "a freshly created row does not know the image was hidden, so "
                 "the state is lost to delegate recycling");
        QVERIFY(d.root->findChild<QQuickItem *>(
                    QStringLiteral("mediaHiddenPlaceholder")) != nullptr);

        QVariantMap other = baseFixture(controller);
        other.insert(QStringLiteral("isImage"), true);
        other.insert(QStringLiteral("mediaWidth"), 400);
        other.insert(QStringLiteral("mediaHeight"), 400);
        other.insert(QStringLiteral("mediaSourceAvailable"), true);
        other.insert(QStringLiteral("mediaKey"), QStringLiteral("$another"));
        other.insert(QStringLiteral("eventId"), QStringLiteral("$another"));
        Delegate e;
        QVERIFY(createDelegate(controller, other, e));
        QVERIFY(!e.root->property("mediaHidden").toBool());
    }

    void stickersAreHideableAndVideosAreNot()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap sticker = baseFixture(controller);
        sticker.insert(QStringLiteral("isSticker"), true);
        sticker.insert(QStringLiteral("mediaWidth"), 160);
        sticker.insert(QStringLiteral("mediaHeight"), 160);
        sticker.insert(QStringLiteral("mediaSourceAvailable"), true);
        sticker.insert(QStringLiteral("mediaKey"), QStringLiteral("$sticker"));
        Delegate s;
        QVERIFY(createDelegate(controller, sticker, s));
        QVERIFY(s.root->property("mediaHideable").toBool());
        const qreal before = s.root->height();
        controller.mediaVisibility()->hide(QStringLiteral("$sticker"));
        QCoreApplication::processEvents();
        QVERIFY(s.root->findChild<QQuickItem *>(
                    QStringLiteral("mediaHiddenPlaceholder")) != nullptr);
        QVERIFY2(qAbs(s.root->height() - before) < 1.0,
                 "hiding a sticker moved the timeline");

        QVariantMap video = baseFixture(controller);
        video.insert(QStringLiteral("isVideo"), true);
        video.insert(QStringLiteral("mediaWidth"), 1280);
        video.insert(QStringLiteral("mediaHeight"), 720);
        video.insert(QStringLiteral("mediaSourceAvailable"), true);
        video.insert(QStringLiteral("mediaKey"), QStringLiteral("$video"));
        Delegate v;
        QVERIFY(createDelegate(controller, video, v));
        QVERIFY2(!v.root->property("mediaHideable").toBool(),
                 "a video row offers a control that was deliberately scoped to "
                 "images and stickers");
    }

    void fullHiddenSetKeepsExistingChoicesUntilExplicitlyShown()
    {
        MediaVisibilityStore store;
        for (int i = 0; i < MediaVisibilityStore::kMaxHidden; ++i)
            store.hide(QStringLiteral("$k%1").arg(i));
        QSignalSpy changes(&store, &MediaVisibilityStore::hiddenChanged);
        store.hide(QStringLiteral("$extra"));
        QCOMPARE(changes.count(), 0);
        QVERIFY(store.isHidden(QStringLiteral("$k0")));
        QVERIFY(!store.isHidden(QStringLiteral("$extra")));
        store.show(QStringLiteral("$k1"));
        store.hide(QStringLiteral("$extra"));
        QCOMPARE(store.hiddenCount(), MediaVisibilityStore::kMaxHidden);
        QVERIFY(store.isHidden(QStringLiteral("$extra")));
        store.clear();
        QCOMPARE(store.hiddenCount(), 0);
        store.hide(QString());
        QCOMPARE(store.hiddenCount(), 0);
        QVERIFY(!store.isHidden(QString()));
    }

    void consecutiveImagesDrawAsATwoColumnGridInEveryLayout()
    {
        AppController controller(AppController::MockBackend);
        const auto restore = qScopeGuard([&controller] {
            controller.settings()->setMessageLayout(0);
        });
        for (int layout = 0; layout <= 3; ++layout) {
            controller.settings()->setMessageLayout(layout);
            Delegate d;
            QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
            QTRY_VERIFY(d.root->height() > 0);
            auto *grid = d.root->findChild<QQuickItem *>(QStringLiteral("imageGrid"));
            QVERIFY2(grid, qPrintable(QStringLiteral("layout %1: no grid").arg(layout)));
            QVERIFY(!d.root->findChild<QQuickItem *>(QStringLiteral("imageMedia")));
            QList<QQuickItem *> tiles;
            collectItems(grid, QStringLiteral("imageGridTile"), tiles);
            QCOMPARE(tiles.size(), 3);

            const QRectF gridInRow = grid->mapRectToItem(
                d.root, QRectF(0, 0, grid->width(), grid->height()));
            QVERIFY2(gridInRow.width() > 0 && gridInRow.height() > 0
                         && gridInRow.left() >= 0 && gridInRow.top() >= 0
                         && gridInRow.right() <= d.root->width() + 0.5
                         && gridInRow.bottom() <= d.root->height() + 0.5,
                     qPrintable(QStringLiteral("layout %1: grid %2,%3 %4x%5 outside "
                                               "its row %6x%7")
                                    .arg(layout).arg(gridInRow.left())
                                    .arg(gridInRow.top()).arg(gridInRow.width())
                                    .arg(gridInRow.height()).arg(d.root->width())
                                    .arg(d.root->height())));
            QList<QRectF> rects;
            for (QQuickItem *tile : std::as_const(tiles)) {
                const QRectF r = tile->mapRectToItem(
                    grid, QRectF(0, 0, tile->width(), tile->height()));
                QVERIFY(r.width() >= 48);
                QCOMPARE(r.width(), r.height());
                QVERIFY2(r.left() >= 0 && r.top() >= 0
                             && r.right() <= grid->width() + 0.5
                             && r.bottom() <= grid->height() + 0.5,
                         qPrintable(QStringLiteral("layout %1: a tile outside its grid")
                                        .arg(layout)));
                for (const QRectF &other : std::as_const(rects))
                    QVERIFY2(!r.intersects(other),
                             qPrintable(QStringLiteral("layout %1: tiles overlap")
                                            .arg(layout)));
                rects << r;
            }
            std::sort(rects.begin(), rects.end(), [](const QRectF &a, const QRectF &b) {
                return a.top() < b.top() || (a.top() == b.top() && a.left() < b.left());
            });
            QCOMPARE(rects.at(0).top(), rects.at(1).top());
            QVERIFY(rects.at(1).left() > rects.at(0).right());
            QVERIFY(rects.at(2).top() > rects.at(0).bottom());
            QCOMPARE(rects.at(2).left(), rects.at(0).left());
            QCOMPARE(d.warnings, QStringList{});
        }
    }

    void imageGridNarrowsWithTheRowOnResize()
    {
        AppController controller(AppController::MockBackend);
        const auto restore = qScopeGuard([&controller] {
            controller.settings()->setMessageLayout(0);
        });
        controller.settings()->setMessageLayout(0);
        Delegate d;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
        auto *grid = d.root->findChild<QQuickItem *>(QStringLiteral("imageGrid"));
        QVERIFY(grid);
        QTRY_VERIFY(grid->width() > 300);
        QCOMPARE(gridTiles(d.root).size(), 3);
        QVERIFY(grid->property("implicitWidth").toReal() > 300);

        // No event processing below: the polished row width still holds the wide row.
        d.root->setWidth(320);
        const qreal cap320 = d.root->property("contentInnerCap").toReal();
        const qreal grid320 = grid->property("implicitWidth").toReal();
        QVERIFY2(cap320 > 0 && cap320 < 360,
                 qPrintable(QStringLiteral("cap at 320px row: %1").arg(cap320)));
        QVERIFY2(grid320 <= cap320 + 0.5,
                 qPrintable(QStringLiteral("grid %1 wider than cap %2 at 320px")
                                .arg(grid320).arg(cap320)));

        d.root->setWidth(260);
        const qreal cap260 = d.root->property("contentInnerCap").toReal();
        const qreal grid260 = grid->property("implicitWidth").toReal();
        QVERIFY2(cap260 > 0 && cap260 < cap320,
                 qPrintable(QStringLiteral("cap at 260px row: %1").arg(cap260)));
        QVERIFY2(grid260 <= cap260 + 0.5,
                 qPrintable(QStringLiteral("grid %1 wider than cap %2 at 260px")
                                .arg(grid260).arg(cap260)));

        d.root->setWidth(320);
        bool settled = false;
        for (int i = 0; i < 50 && !settled; ++i) {
            QCoreApplication::processEvents();
            const QRectF r = grid->mapRectToItem(
                d.root, QRectF(0, 0, grid->width(), grid->height()));
            settled = r.left() >= 0 && r.right() <= d.root->width() + 0.5
                      && r.width() > 0 && r.width() < 360;
        }
        QVERIFY2(settled,
                 qPrintable(QStringLiteral("grid still outside its 320px row")));
        QCOMPARE(d.warnings, QStringList{});
    }

    void aGridMembersRowCollapsesUnlessEmbedsCollapse()
    {
        AppController controller(AppController::MockBackend);
        QVariantMap follower = gridLeaderFixture(controller);
        follower.insert(QStringLiteral("imageGridIndex"), 1);
        follower.insert(QStringLiteral("imageGridItems"), QVariantList{});
        Delegate d;
        QVERIFY(createDelegate(controller, follower, d));
        QVERIFY(!d.root->isVisible());
        QCOMPARE(d.root->implicitHeight(), 0.0);

        controller.settings()->setCollapseEmbeds(true);
        const auto restore = qScopeGuard([&controller] {
            controller.settings()->setCollapseEmbeds(false);
        });
        Delegate shown;
        QVERIFY(createDelegate(controller, follower, shown));
        QVERIFY(shown.root->isVisible());
        QVERIFY(shown.root->implicitHeight() > 0);
        Delegate leader;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), leader));
        QVERIFY(!leader.root->findChild<QQuickItem *>(QStringLiteral("imageGrid")));
    }

    void eachGridTileOpensItsOwnMessagesMenu()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
Item {
    id: view
    height: 10000
    property real contentY: 0
    property bool roomEncrypted: false
    property bool isDirectRoom: false
    property string askedId: ""
    property int memberMenus: 0
    property bool memberMenuInOverlay: false
    property string transientInteractionOwner: ""
    property string hoveredActionsKey: ""
    property string pinnedActionsKey: ""
    property bool threadContext: false
    property Item member: Item {
        function openContextMenu(x, y, inOverlay) {
            view.memberMenus++
            view.memberMenuInOverlay = inOverlay === true
        }
    }
    function delegateForStableId(stableId) {
        askedId = stableId
        return member
    }
    function stateGroupExpanded(groupId) { return false }
}
)QML",
                          QUrl());
        QObject *view = component.create();
        QVERIFY2(view, qPrintable(component.errorString()));
        view->setParent(d.root);
        d.root->setProperty("timelineView", QVariant::fromValue(view));
        QCoreApplication::processEvents();

        auto *grid = d.root->findChild<QQuickItem *>(QStringLiteral("imageGrid"));
        QVERIFY(grid);
        QList<QQuickItem *> tiles;
        collectItems(grid, QStringLiteral("imageGridTile"), tiles);
        QCOMPARE(tiles.size(), 3);
        QQuickItem *third = nullptr;
        QQuickItem *own = nullptr;
        for (QQuickItem *tile : std::as_const(tiles)) {
            const QString id = tile->property("stableId").toString();
            if (id == QLatin1String("third-item"))
                third = tile;
            else if (id == QLatin1String("fixture-item"))
                own = tile;
        }
        QVERIFY(third && own);

        QVERIFY(testsupport::clickWhenSettled(d.window.get(), third, QPointF(0.5, 0.5),
                                              Qt::RightButton));
        QTRY_COMPARE(view->property("memberMenus").toInt(), 1);
        QCOMPARE(view->property("askedId").toString(), QStringLiteral("third-item"));
        QVERIFY(view->property("memberMenuInOverlay").toBool());
        QVERIFY(!d.root->findChild<QObject *>(QStringLiteral("messageContextMenu")));

        view->setProperty("askedId", QString());
        QVERIFY(testsupport::clickWhenSettled(d.window.get(), own, QPointF(0.5, 0.5),
                                              Qt::RightButton));
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = d.root->findChild<QObject *>(
                         QStringLiteral("messageContextMenu"))) != nullptr);
        QTRY_VERIFY(menu->property("opened").toBool());
        QCOMPARE(d.root->property("menuEventId").toString(), QStringLiteral("$fixture"));
        QCOMPARE(view->property("memberMenus").toInt(), 1);
        QVERIFY(view->property("askedId").toString().isEmpty());
    }

    void gridTilesAreInOrderAsKeyboardStops()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
        QTRY_VERIFY(d.root->height() > 0);

        auto *next = new QQuickItem(d.window->contentItem());
        next->setObjectName(QStringLiteral("gridNextControl"));
        next->setWidth(10);
        next->setHeight(10);
        next->setActiveFocusOnTab(true);

        const auto tiles = gridTiles(d.root);
        QCOMPARE(tiles.size(), 3);
        for (int i = 0; i < tiles.size(); ++i) {
            QVERIFY2(tiles.at(i)->activeFocusOnTab(),
                     qPrintable(QStringLiteral("tile %1 is not a Tab stop")
                                    .arg(i + 1)));
            QCOMPARE(QQmlProperty(tiles.at(i),
                                  QStringLiteral("Accessible.name"),
                                  qmlContext(tiles.at(i))).read().toString(),
                     QStringLiteral("Image %1 of 3").arg(i + 1));
        }

        const QColor idle = QQmlProperty(tiles.at(0),
                                         QStringLiteral("border.color"),
                                         qmlContext(tiles.at(0)))
                               .read().value<QColor>();
        tiles.at(0)->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(tiles.at(0)->hasActiveFocus());
        QTRY_COMPARE(QQmlProperty(tiles.at(0), QStringLiteral("border.width"),
                                  qmlContext(tiles.at(0))).read().toInt(), 2);
        const QColor focused = QQmlProperty(tiles.at(0),
                                            QStringLiteral("border.color"),
                                            qmlContext(tiles.at(0)))
                                  .read().value<QColor>();
        QVERIFY2(focused != idle,
                 "a focused tile does not draw the focus ring");

        QTest::keyClick(d.window.get(), Qt::Key_Tab);
        QTRY_VERIFY(tiles.at(1)->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Tab);
        QTRY_VERIFY(tiles.at(2)->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Tab);
        QTRY_VERIFY2(next->hasActiveFocus(),
                     "Tab past the last tile did not reach the next control");
        QTest::keyClick(d.window.get(), Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(tiles.at(2)->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(tiles.at(1)->hasActiveFocus());
        QCOMPARE(d.warnings, QStringList{});
    }

    void gridTileEnterOpensThatTilesImage()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
import MatrixClient
Item {
    id: view
    property int openCalls: 0
    property string openedKey: ""
    readonly property bool isOpen: viewer.opened
    readonly property string currentKey:
        viewer.current ? (viewer.current.mediaKey || "") : ""
    function openImage(mediaKey, httpUrl) {
        openCalls++
        openedKey = mediaKey
        viewer.openFor(mediaKey, httpUrl)
    }
    function closeViewer() { viewer.close() }
    function attachViewer() { viewer.parent = view }
    width: 640
    height: 480
    ImageViewerOverlay { id: viewer }
}
)QML", QUrl());
        QObject *view = component.create();
        QVERIFY2(view, qPrintable(component.errorString()));
        auto *viewItem = qobject_cast<QQuickItem *>(view);
        QVERIFY(viewItem);
        viewItem->setParentItem(d.root);
        d.root->setProperty("timelineView", QVariant::fromValue(view));
        QVERIFY(QMetaObject::invokeMethod(view, "attachViewer"));
        QCoreApplication::processEvents();

        const auto tiles = gridTiles(d.root);
        QCOMPARE(tiles.size(), 3);
        tiles.at(2)->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(tiles.at(2)->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTRY_COMPARE(view->property("openCalls").toInt(), 1);
        QCOMPARE(view->property("openedKey").toString(),
                 QStringLiteral("$third"));
        QTRY_VERIFY2(view->property("isOpen").toBool(),
                     qPrintable(QStringLiteral("viewer did not open: %1")
                                    .arg(d.warnings.join(QStringLiteral(" | ")))));
        QCOMPARE(view->property("currentKey").toString(),
                 QStringLiteral("$third"));
        QMetaObject::invokeMethod(view, "closeViewer");
        QTRY_VERIFY(!view->property("isOpen").toBool());

        tiles.at(1)->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(tiles.at(1)->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Space);
        QTRY_COMPARE(view->property("openCalls").toInt(), 2);
        QCOMPARE(view->property("openedKey").toString(),
                 QStringLiteral("$second"));
        QTRY_VERIFY(view->property("isOpen").toBool());
        QCOMPARE(view->property("currentKey").toString(),
                 QStringLiteral("$second"));
        QMetaObject::invokeMethod(view, "closeViewer");
        QTRY_VERIFY(!view->property("isOpen").toBool());
        QCOMPARE(d.warnings, QStringList{});
    }

    void gridTileMenuKeyOpensThatTilesMenu()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
Item {
    id: view
    property string askedId: ""
    property int memberMenus: 0
    property bool memberMenuInOverlay: false
    property Item member: Item {
        function openContextMenu(x, y, inOverlay) {
            view.memberMenus++
            view.memberMenuInOverlay = inOverlay === true
        }
    }
    function delegateForStableId(stableId) {
        askedId = stableId
        return member
    }
}
)QML", QUrl());
        QObject *view = component.create();
        QVERIFY2(view, qPrintable(component.errorString()));
        view->setParent(d.root);
        d.root->setProperty("timelineView", QVariant::fromValue(view));
        QCoreApplication::processEvents();

        const auto tiles = gridTiles(d.root);
        QCOMPARE(tiles.size(), 3);
        QQuickItem *third = tiles.at(2);
        third->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(third->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Menu);
        QTRY_COMPARE(view->property("memberMenus").toInt(), 1);
        QCOMPARE(view->property("askedId").toString(),
                 QStringLiteral("third-item"));
        QVERIFY(view->property("memberMenuInOverlay").toBool());

        view->setProperty("askedId", QString());
        QTest::keyClick(d.window.get(), Qt::Key_F10, Qt::ShiftModifier);
        QTRY_COMPARE(view->property("memberMenus").toInt(), 2);
        QCOMPARE(view->property("askedId").toString(),
                 QStringLiteral("third-item"));
        QCOMPARE(d.warnings, QStringList{});
    }

    void gridTileEscapeReturnsFocusToTheTile()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
import MatrixClient
Item {
    id: view
    readonly property bool isOpen: viewer.opened
    function openImage(mediaKey, httpUrl) { viewer.openFor(mediaKey, httpUrl) }
    function attachViewer() { viewer.parent = view }
    width: 640
    height: 480
    ImageViewerOverlay { id: viewer }
}
)QML", QUrl());
        QObject *view = component.create();
        QVERIFY2(view, qPrintable(component.errorString()));
        auto *viewItem = qobject_cast<QQuickItem *>(view);
        QVERIFY(viewItem);
        viewItem->setParentItem(d.root);
        d.root->setProperty("timelineView", QVariant::fromValue(view));
        QVERIFY(QMetaObject::invokeMethod(view, "attachViewer"));
        QCoreApplication::processEvents();

        const auto tiles = gridTiles(d.root);
        QCOMPARE(tiles.size(), 3);
        QQuickItem *third = tiles.at(2);
        third->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(third->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTRY_VERIFY2(view->property("isOpen").toBool(),
                     qPrintable(QStringLiteral("viewer did not open: %1")
                                    .arg(d.warnings.join(QStringLiteral(" | ")))));
        QTest::keyClick(d.window.get(), Qt::Key_Escape);
        QTRY_VERIFY(!view->property("isOpen").toBool());
        QTRY_VERIFY2(third->hasActiveFocus(),
                     "Escape did not return focus to the tile");

        QQuickItem *own = tiles.at(0);
        own->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(own->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_F10, Qt::ShiftModifier);
        QObject *menu = nullptr;
        QTRY_VERIFY((menu = d.root->findChild<QObject *>(
                         QStringLiteral("messageContextMenu"))) != nullptr);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTest::keyClick(d.window.get(), Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QTRY_VERIFY2(own->hasActiveFocus(),
                     "Escape from the menu did not return focus to the tile");
        QCOMPARE(d.warnings, QStringList{});
    }

    void hiddenGridTileStaysGuardedFromTheKeyboard()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
import MatrixClient
Item {
    id: view
    property int openCalls: 0
    readonly property bool isOpen: viewer.opened
    readonly property string currentKey:
        viewer.current ? (viewer.current.mediaKey || "") : ""
    function openImage(mediaKey, httpUrl) {
        openCalls++
        viewer.openFor(mediaKey, httpUrl)
    }
    function attachViewer() { viewer.parent = view }
    width: 640
    height: 480
    ImageViewerOverlay { id: viewer }
}
)QML", QUrl());
        QObject *view = component.create();
        QVERIFY2(view, qPrintable(component.errorString()));
        auto *viewItem = qobject_cast<QQuickItem *>(view);
        QVERIFY(viewItem);
        viewItem->setParentItem(d.root);
        d.root->setProperty("timelineView", QVariant::fromValue(view));
        QVERIFY(QMetaObject::invokeMethod(view, "attachViewer"));
        QCoreApplication::processEvents();

        controller.mediaVisibility()->hide(QStringLiteral("$second"));
        const auto tiles = gridTiles(d.root);
        QCOMPARE(tiles.size(), 3);
        QQuickItem *second = tiles.at(1);
        QTRY_VERIFY(second->property("hiddenNow").toBool());
        QVERIFY2(!second->activeFocusOnTab(),
                 "a hidden tile is a Tab stop");

        second->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(second->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTest::keyClick(d.window.get(), Qt::Key_Space);
        QCOMPARE(view->property("openCalls").toInt(), 0);

        QQuickItem *hiddenPlaceholder = nullptr;
        QTRY_VERIFY2((hiddenPlaceholder = second->findChild<QQuickItem *>(
                          QStringLiteral("mediaHiddenPlaceholder"))),
                     "a hidden tile offers no reveal control");
        QQuickItem *reveal = hiddenPlaceholder;
        while (reveal && !reveal->activeFocusOnTab())
            reveal = reveal->parentItem();
        QVERIFY2(reveal, "the reveal control is not a Tab stop");
        reveal->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(reveal->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTRY_VERIFY(!controller.mediaVisibility()->isHidden(
            QStringLiteral("$second")));

        QTRY_VERIFY2(second->activeFocusOnTab(),
                     "a revealed tile did not become a Tab stop");
        second->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(second->hasActiveFocus());
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTRY_COMPARE(view->property("openCalls").toInt(), 1);
        QTRY_VERIFY2(view->property("isOpen").toBool(),
                     qPrintable(QStringLiteral("viewer did not open: %1")
                                    .arg(d.warnings.join(QStringLiteral(" | ")))));
        QCOMPARE(view->property("currentKey").toString(),
                 QStringLiteral("$second"));
        QCOMPARE(d.warnings, QStringList{});
    }

    void gridTileKeyboardStandsDownWhenSelectionBegins()
    {
        AppController controller(AppController::MockBackend);
        Delegate d;
        QVERIFY(createDelegate(controller, gridLeaderFixture(controller), d));
        QQmlComponent component(d.engine.get());
        component.setData(R"QML(
import QtQuick
Item {
    id: view
    property int openCalls: 0
    property int memberMenus: 0
    property Item member: Item {
        function openContextMenu(x, y, inOverlay) { view.memberMenus++ }
    }
    function openImage(mediaKey, httpUrl) { view.openCalls++ }
    function delegateForStableId(stableId) { return member }
}
)QML", QUrl());
        QObject *view = component.create();
        QVERIFY2(view, qPrintable(component.errorString()));
        view->setParent(d.root);
        d.root->setProperty("timelineView", QVariant::fromValue(view));
        QCoreApplication::processEvents();

        QCOMPARE(gridTiles(d.root).size(), 3);
        // The production grid is dropped in selection mode, so hold a live
        // copy of the same component to see what a focused tile does in the
        // instant the mode changes.
        QQmlExpression expression(qmlContext(d.root), d.root,
                                  QStringLiteral("imageGridComponent"));
        auto *gridComponent = qobject_cast<QQmlComponent *>(
            expression.evaluate().value<QObject *>());
        QVERIFY2(gridComponent, qPrintable(expression.error().toString()));
        QObject *gridObject = gridComponent->create(qmlContext(d.root));
        QVERIFY2(gridObject, qPrintable(gridComponent->errorString()));
        auto *grid = qobject_cast<QQuickItem *>(gridObject);
        QVERIFY(grid);
        grid->setObjectName(QStringLiteral("standaloneImageGrid"));
        grid->setWidth(grid->implicitWidth());
        grid->setHeight(grid->implicitHeight());
        grid->setParentItem(d.root);
        QList<QQuickItem *> copyTiles;
        collectItems(grid, QStringLiteral("imageGridTile"), copyTiles);
        QCOMPARE(copyTiles.size(), 3);
        QQuickItem *third = copyTiles.at(2);
        third->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(third->hasActiveFocus());
        QVERIFY(third->activeFocusOnTab());

        controller.forward()->beginSelecting(
            QStringLiteral("!room:mock.local"));
        QVERIFY(controller.forward()->selecting());

        // Qt refuses to retract the tab stop of the item that already holds
        // focus, so the focused tile's keys must stand down themselves.
        QTest::keyClick(d.window.get(), Qt::Key_Return);
        QTest::keyClick(d.window.get(), Qt::Key_Space);
        QTest::keyClick(d.window.get(), Qt::Key_Menu);
        QTest::keyClick(d.window.get(), Qt::Key_F10, Qt::ShiftModifier);
        QCOMPARE(view->property("openCalls").toInt(), 0);
        QCOMPARE(view->property("memberMenus").toInt(), 0);
        QVERIFY2(!copyTiles.at(0)->activeFocusOnTab(),
                 "an unfocused follower tile is still a Tab stop while "
                 "messages are being selected");
        QVERIFY2(!copyTiles.at(1)->activeFocusOnTab(),
                 "an unfocused follower tile is still a Tab stop while "
                 "messages are being selected");

        QTRY_VERIFY2(!d.root->findChild<QQuickItem *>(
                         QStringLiteral("imageGrid")),
                     "the grid survived the switch into message selection");
        controller.forward()->cancelSelecting();
    }

private:
    QTemporaryDir m_configHome;
};

QTEST_MAIN(MediaPlaceholderQmlTest)
#include "MediaPlaceholderQmlTest.moc"
