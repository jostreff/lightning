#include <QtTest/QtTest>

#include <QDir>
#include <QFile>
#include <QMap>
#include <QRegularExpression>

class ModalBackdropCloseContractTest : public QObject
{
    Q_OBJECT

    static QString read(const QString &path)
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString{};
    }

private Q_SLOTS:
    void everyEscapeOnlyPopupIsAKnownException()
    {
        const QMap<QString, int> keepsEscapeOnly = {
            {"AboutToolsSection.qml", 1}, {"AccountMenu.qml", 2}, {"AddWidgetDialog.qml", 1},
            {"AttachmentImageEditDialog.qml", 1}, {"AttachmentRenameDialog.qml", 1},
            {"AutomationPanel.qml", 1}, {"CallHeaderBar.qml", 1}, {"CreateCardDialog.qml", 1},
            {"CreatePollDialog.qml", 1}, {"DocumentEditor.qml", 1},
            {"EmojiCompletionPopup.qml", 1},
            {"EncryptionBrokenPrompt.qml", 1}, {"ExportRoomDialog.qml", 1},
            {"FileChooserDialog.qml", 2}, {"ForwardMessageDialog.qml", 1},
            {"ForwardSelectionDialog.qml", 1}, {"HandoffDialog.qml", 1},
            {"ImageCropDialog.qml", 1}, {"ImageViewerOverlay.qml", 1}, {"JumpToDateDialog.qml", 1},
            {"LeaveRoomConfirmDialog.qml", 1}, {"LogExportCard.qml", 2}, {"LoginScreen.qml", 1},
            {"MediaVolumeControl.qml", 1}, {"MemberProfilePopover.qml", 2},
            {"MentionPopup.qml", 1}, {"MessageComposerBar.qml", 1},
            {"ModerationQueueDialog.qml", 1}, {"NotificationRulesSettings.qml", 1},
            {"PrivateImageRepublishDialog.qml", 1}, {"QrLoginDialog.qml", 1},
            {"ReportDialog.qml", 2}, {"RoomCloseDialog.qml", 1}, {"RoomInfoPanel.qml", 2},
            {"RoomKnowledgeDialog.qml", 1}, {"RoomUpgradeDialog.qml", 1}, {"RoomsPanel.qml", 1},
            {"ScratchpadPanel.qml", 1}, {"ScreenSharePicker.qml", 1}, {"SendLaterDialog.qml", 1},
            {"SlashCommandPopup.qml", 1}, {"SpaceMemberActionDialog.qml", 1},
            {"StatusDialog.qml", 1}, {"StickerPackEditor.qml", 1}, {"ThemeEditorDialog.qml", 1},
            {"UiaPromptDialog.qml", 1}, {"UpdateAvailableDialog.qml", 1},
            {"VerificationDialog.qml", 1},
            {"VideoViewerOverlay.qml", 1},
        };
        const QRegularExpression policy(QStringLiteral("^\\s*closePolicy:[^\\n]*$"),
                                        QRegularExpression::MultilineOption);
        QMap<QString, int> found;
        int scanned = 0;
        const QDir dir(QStringLiteral(QML_DIR));
        for (const QString &name : dir.entryList({QStringLiteral("*.qml")}, QDir::Files)) {
            const QString source = read(dir.filePath(name));
            QVERIFY2(!source.isEmpty(), qPrintable(name));
            ++scanned;
            auto it = policy.globalMatch(source);
            while (it.hasNext()) {
                if (!it.next().captured().contains(QLatin1String("CloseOnPressOutside")))
                    ++found[name];
            }
        }
        QVERIFY2(scanned > 200, qPrintable(QString::number(scanned)));
        QCOMPARE(found, keepsEscapeOnly);
    }

    void thePanelsAndListsCloseOnTheBackdrop()
    {
        const QStringList closing = {
            "ActivityCenterPanel", "DraftShelfDialog", "EditHistoryDialog", "EventSourceDialog",
            "MessageBacklinksDialog", "ModerationQueueDialog", "WidgetOpenSheet", "ShareTargetDialog",
        };
        for (const QString &name : closing) {
            const QString source = read(QStringLiteral(QML_DIR "/") + name + QStringLiteral(".qml"));
            QVERIFY2(!source.isEmpty(), qPrintable(name));
            QVERIFY2(source.contains(QStringLiteral(
                         "closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside")),
                     qPrintable(name));
        }
    }

    void aDialogWithAnEditInProgressDoesNotCloseOnTheBackdrop()
    {
        const QMap<QString, QString> guarded = {
            {"SnippetPicker", "root.editing ?"},
            {"SavedMessagesPanel", "root.editingRows > 0 ?"},
            {"PolicyListDialog", "entityField.text.length > 0"},
        };
        for (auto it = guarded.cbegin(); it != guarded.cend(); ++it) {
            const QString source = read(QStringLiteral(QML_DIR "/") + it.key() + QStringLiteral(".qml"));
            QVERIFY2(!source.isEmpty(), qPrintable(it.key()));
            const QRegularExpression line(QStringLiteral("^\\s*closePolicy:[^\\n]*$"),
                                          QRegularExpression::MultilineOption);
            const QString policy = line.match(source).captured();
            QVERIFY2(policy.contains(it.value()), qPrintable(it.key() + ": " + policy));
            QVERIFY2(policy.contains(QStringLiteral(
                         "? Popup.CloseOnEscape : (Popup.CloseOnEscape | Popup.CloseOnPressOutside)")),
                     qPrintable(it.key() + ": " + policy));
        }
    }
};

QTEST_MAIN(ModalBackdropCloseContractTest)
#include "ModalBackdropCloseContractTest.moc"
