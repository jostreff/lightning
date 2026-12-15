#include "app/AllocatorPolicy.h"
#include "app/IdleTrim.h"
#include "app/ProcessMemory.h"

#include <QTest>

#include <cstdlib>
#include <cstring>

class AllocatorPolicyTest : public QObject
{
    Q_OBJECT

#if defined(__GLIBC__)
    static size_t mappedBytes() { return mallinfo2().hblkhd; }

    static bool servedByMmap(size_t bytes)
    {
        const size_t before = mappedBytes();
        void *volatile block = std::malloc(bytes);
        std::memset(block, 1, bytes);
        const bool mapped = mappedBytes() >= before + bytes;
        std::free(block);
        return mapped && mappedBytes() == before;
    }
#endif

private slots:
    void aFreedBlockDoesNotMoveTheThreshold()
    {
#if defined(__GLIBC__)
        QVERIFY(lightning::applyAllocatorPolicy());
        constexpr size_t kPayload = 4 * 1024 * 1024;
        QVERIFY(servedByMmap(kPayload));
        QVERIFY(servedByMmap(kPayload));
        // Above the 2 MiB trim bound, so it never fits the heap's free top and only the threshold decides.
        QVERIFY(servedByMmap(3 * 1024 * 1024));
#else
        QSKIP("glibc only");
#endif
    }

    void theResidentSetIsReadFromProcStatus()
    {
#if defined(__linux__)
        const qint64 before = lightning::residentSetKiB();
        QVERIFY2(before > 0, qPrintable(QString::number(before)));
        constexpr size_t kBlock = 64 * 1024 * 1024;
        char *volatile block = static_cast<char *>(std::malloc(kBlock));
        std::memset(block, 1, kBlock);
        const qint64 after = lightning::residentSetKiB();
        std::free(block);
        QVERIFY2(after >= before + 32 * 1024, qPrintable(QStringLiteral("%1 -> %2").arg(before).arg(after)));
#else
        QSKIP("Linux only");
#endif
    }

    void aCallKeepsAFreedFrameInTheHeap()
    {
#if defined(__GLIBC__)
        QVERIFY(lightning::applyAllocatorPolicy());
        constexpr size_t kFrame = 1920 * 1080 * 4;
        lightning::CallAllocatorHold hold;
        hold.engage();
        void *volatile frame = std::malloc(kFrame);
        std::memset(frame, 1, kFrame);
        const size_t held = mallinfo2().arena;
        std::free(frame);
        QCOMPARE(mallinfo2().arena, held);
        hold.release();
#else
        QSKIP("glibc only");
#endif
    }

    void aCallLiftsTheThresholdUntilTheLastOneEnds()
    {
#if defined(__GLIBC__)
        QVERIFY(lightning::applyAllocatorPolicy());
        constexpr size_t kFrame = 1920 * 1080 * 4;
        QVERIFY(servedByMmap(kFrame));
        {
            lightning::CallAllocatorHold first;
            first.engage();
            first.engage();
            QCOMPARE(lightning::CallAllocatorHold::activeCalls(), 1);
            QVERIFY(!servedByMmap(kFrame));
            {
                lightning::CallAllocatorHold second;
                second.engage();
                QCOMPARE(lightning::CallAllocatorHold::activeCalls(), 2);
                second.release();
                second.release();
                QCOMPARE(lightning::CallAllocatorHold::activeCalls(), 1);
                QVERIFY(!servedByMmap(kFrame));
            }
        }
        QCOMPARE(lightning::CallAllocatorHold::activeCalls(), 0);
        QVERIFY(servedByMmap(kFrame));
#else
        QSKIP("glibc only");
#endif
    }

    static lightning::IdleTrimState ready()
    {
        lightning::IdleTrimState s;
        s.msSinceInput = lightning::kIdleTrimQuietMs;
        s.freeArenaBytes = static_cast<qint64>(lightning::kIdleTrimMinFreeBytes);
        return s;
    }

private slots:
    void idleTrimNeedsEveryCondition()
    {
        using lightning::shouldIdleTrim;
        QVERIFY(shouldIdleTrim(ready()));

        auto s = ready();
        s.msSinceInput -= 1;
        QVERIFY2(!shouldIdleTrim(s), "input within the quiet window");
        s.windowHidden = true;
        QVERIFY2(shouldIdleTrim(s), "a hidden window needs no quiet window");

        s = ready();
        s.activeCalls = 1;
        QVERIFY(!shouldIdleTrim(s));

        s = ready();
        s.freeArenaBytes -= 1;
        QVERIFY2(!shouldIdleTrim(s), "below the free threshold");
        s.freeArenaBytes = -1;
        QVERIFY2(!shouldIdleTrim(s), "allocator cannot say");
    }

    void idleTrimRunsOncePerWindow()
    {
        using lightning::shouldIdleTrim;
        auto s = ready();
        s.msSinceLastTrim = 0;
        QVERIFY(!shouldIdleTrim(s));
        s.msSinceLastTrim = lightning::kIdleTrimMinGapMs - 1;
        QVERIFY(!shouldIdleTrim(s));
        s.msSinceLastTrim = lightning::kIdleTrimMinGapMs;
        QVERIFY(shouldIdleTrim(s));
    }

    void idleTrimWaitIsOnlyForTime()
    {
        using lightning::idleTrimWaitMs;
        auto s = ready();
        s.msSinceInput = 10 * 1000;
        QCOMPARE(idleTrimWaitMs(s), lightning::kIdleTrimQuietMs - 10 * 1000);
        s.msSinceLastTrim = 60 * 1000;
        QCOMPARE(idleTrimWaitMs(s), lightning::kIdleTrimMinGapMs - 60 * 1000);
        s.activeCalls = 1;
        QCOMPARE(idleTrimWaitMs(s), qint64(-1));
        s = ready();
        s.freeArenaBytes = 0;
        QCOMPARE(idleTrimWaitMs(s), qint64(-1));
    }

    void inputRestartsTheIdleClockOnEveryPlatform()
    {
        struct Probe : lightning::IdleTrim
        {
            using lightning::IdleTrim::eventFilter;
        } trim;
        QObject target;
        QTest::qSleep(60);
        QVERIFY(trim.msSinceInput() >= 60);
        QElapsedTimer sincePress;
        sincePress.start();
        QEvent key(QEvent::KeyPress);
        trim.eventFilter(&target, &key);
        // Idle clock first: a restarted one can never be ahead of a clock
        // started before the press, however long the runner stalls.
        const qint64 idle = trim.msSinceInput();
        QVERIFY2(idle <= sincePress.elapsed(), "a key press did not count as input");
    }

    void aCheckIsArmedAtStartupWithoutInput()
    {
#if defined(LIGHTNING_IDLE_TRIM)
        lightning::IdleTrim trim;
        QVERIFY(trim.checkArmed());
#else
        QSKIP("glibc only");
#endif
    }

    void aCheckThatRanArmsTheNextOne()
    {
#if defined(LIGHTNING_IDLE_TRIM)
        struct Probe : lightning::IdleTrim
        {
            using lightning::IdleTrim::onTimeout;
        } trim;
        trim.onTimeout();
        QVERIFY(trim.checkArmed());
        trim.onTimeout();
        QVERIFY(trim.checkArmed());
#else
        QSKIP("glibc only");
#endif
    }

    void aPromptTrimNeedsNoQuietOrGapWindow()
    {
        using lightning::shouldIdleTrim;
        using lightning::shouldPromptTrim;
        auto s = ready();
        s.msSinceInput = 0;
        s.msSinceLastTrim = 0;
        QVERIFY(!shouldIdleTrim(s));
        QVERIFY(shouldPromptTrim(true, 0));
        QVERIFY(!shouldPromptTrim(false, 0));
        QVERIFY(!shouldPromptTrim(true, 1));
    }

    void aPromptTrimArmsAnImminentCheck()
    {
#if defined(LIGHTNING_IDLE_TRIM)
        lightning::IdleTrim trim;
        trim.requestPromptTrim();
        const qint64 remaining = trim.checkRemainingMs();
        QVERIFY2(remaining > 0 && remaining <= 1000,
                 qPrintable(QStringLiteral("remaining=%1").arg(remaining)));
#else
        QSKIP("glibc only");
#endif
    }

    void aPromptTrimWaitsOutACallAndFiresAfterItEnds()
    {
#if defined(LIGHTNING_IDLE_TRIM)
        struct Probe : lightning::IdleTrim
        {
            using lightning::IdleTrim::onTimeout;
        } trim;
        lightning::CallAllocatorHold hold;
        hold.engage();
        trim.requestPromptTrim();
        trim.onTimeout();
        const qint64 duringCall = trim.checkRemainingMs();
        QVERIFY2(duringCall > 0 && duringCall <= 1000,
                 qPrintable(QStringLiteral("duringCall=%1").arg(duringCall)));
        hold.release();
        trim.onTimeout();
        QVERIFY2(trim.checkRemainingMs() > 1000,
                 "the prompt fired, so the normal gap re-arm took over");
#else
        QSKIP("glibc only");
#endif
    }
};

QTEST_GUILESS_MAIN(AllocatorPolicyTest)
#include "AllocatorPolicyTest.moc"
