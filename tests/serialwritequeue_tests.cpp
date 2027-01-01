// 不依赖真实串口的异步发送队列测试：
// - SerialWriteQueue 纯队列：FIFO、上限 1024 项 / 1 MiB、空队列单条超限包；
// - SerialController 离线 API：未打开拒绝、模拟打开后的容量与清理、独占入口停止队列、
//   独占期间拒绝异步入队、嵌套独占、带待发送项析构不悬挂。
#include "serialcontroller.h"
#include "serialwritequeue.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSerialPort>
#include <QThread>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char *name)
{
    if (ok) {
        ++g_pass;
        return;
    }
    ++g_fail;
    std::fprintf(stderr, "[serial-tx-queue] FAIL %s\n", name);
}

bool waitFor(const std::function<bool()> &predicate, int timeoutMs = 3000)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate()) {
        if (timer.elapsed() >= timeoutMs) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    return true;
}

void testQueueFifoAndMetadata()
{
    SerialWriteQueue queue;
    check(queue.isEmpty(), "new queue is empty");
    check(queue.itemCount() == 0 && queue.pendingBytes() == 0, "new queue counters are zero");
    check(!queue.head(nullptr), "empty queue has no head");
    check(!queue.takeHead(1), "empty queue cannot pop");

    const QByteArray first("alpha");
    const QByteArray second("beta!");
    check(!queue.enqueue(QByteArray(), true, false), "empty payload is rejected");
    check(queue.isEmpty(), "rejected empty payload leaves queue empty");
    check(queue.enqueue(first, true, true), "first payload enqueued");
    check(queue.enqueue(second, false, false), "second payload enqueued");
    check(queue.itemCount() == 2, "two items queued");
    check(queue.pendingBytes() == first.size() + second.size(), "pending bytes aggregate queued payloads");

    SerialWriteQueue::Job job;
    check(queue.head(&job), "head available");
    check(job.data == first, "FIFO keeps first payload at head");
    check(job.echo == first && job.forceHex, "echo payload and forceHex capture enqueue options");
    const quint64 firstId = job.id;
    check(firstId != 0, "job id is non-zero");
    check(!queue.takeHead(firstId + 1), "takeHead rejects non-head id");
    check(queue.itemCount() == 2, "mismatched takeHead does not modify queue");
    check(queue.takeHead(firstId), "takeHead pops matching head");
    check(queue.pendingBytes() == second.size(), "takeHead subtracts only popped payload bytes");
    check(queue.head(&job) && job.data == second, "second payload becomes head");
    check(job.id != firstId, "job ids are unique");
    check(job.echo.isEmpty() && !job.forceHex, "no echo requested yields empty echoed payload");
    check(queue.takeHead(job.id), "second payload popped");
    check(queue.isEmpty() && queue.pendingBytes() == 0, "queue idle after last pop");
}

void testQueueItemLimit()
{
    SerialWriteQueue queue;
    const QByteArray one("x");
    bool allAccepted = true;
    for (int index = 0; index < SerialWriteQueue::MaxItems; ++index) {
        allAccepted = queue.enqueue(one, false, false) && allAccepted;
    }
    check(allAccepted, "1024 one-byte items fit the item limit");
    check(queue.itemCount() == SerialWriteQueue::MaxItems, "item count reaches 1024");
    check(queue.pendingBytes() == SerialWriteQueue::MaxItems, "pending bytes reflect 1024 one-byte items");
    check(!queue.enqueue(one, false, false), "1025th item is rejected while queue is non-empty");
    check(queue.itemCount() == SerialWriteQueue::MaxItems, "rejected item leaves item count unchanged");

    SerialWriteQueue::Job job;
    check(queue.head(&job), "full queue still exposes head");
    check(queue.takeHead(job.id), "can pop head from full queue");
    check(queue.itemCount() == SerialWriteQueue::MaxItems - 1, "pop frees one item slot");
    check(queue.enqueue(one, false, false), "replacement item accepted after pop");
    check(!queue.enqueue(one, false, false), "item limit applies again after replacement");
}

void testQueueByteLimitAndOversizedHead()
{
    const QByteArray block(64 * 1024, 'b');
    SerialWriteQueue queue;
    bool allAccepted = true;
    for (int index = 0; index < 16; ++index) {
        allAccepted = queue.enqueue(block, false, false) && allAccepted;
    }
    check(allAccepted, "16 x 64 KiB payloads fit the 1 MiB byte budget");
    check(queue.pendingBytes() == SerialWriteQueue::MaxBytes, "pending bytes reach exactly 1 MiB");
    check(!queue.enqueue(QByteArray(1, 'c'), false, false), "byte beyond 1 MiB is rejected");

    SerialWriteQueue::Job job;
    check(queue.head(&job) && queue.takeHead(job.id), "pop first 64 KiB block");
    check(queue.pendingBytes() == SerialWriteQueue::MaxBytes - block.size(), "pop subtracts block bytes");
    check(queue.enqueue(block, false, false), "bytes freed by pop can be reused");
    check(queue.pendingBytes() == SerialWriteQueue::MaxBytes, "byte budget full again");
    check(!queue.enqueue(QByteArray(1, 'c'), false, false), "one more byte rejected at budget");

    SerialWriteQueue fresh;
    const QByteArray oversized(int(SerialWriteQueue::MaxBytes) + 1, 'o');
    check(fresh.enqueue(oversized, false, false), "empty queue accepts one oversized payload");
    check(fresh.itemCount() == 1 && fresh.pendingBytes() == oversized.size(),
          "oversized payload is counted in full while in flight");
    check(!fresh.enqueue(QByteArray(1, 's'), false, false),
          "non-empty queue rejects anything after an oversized payload");
    check(!fresh.enqueue(oversized, false, false),
          "second oversized payload is rejected");
    check(fresh.head(&job) && job.data == oversized, "oversized payload preserved at head");
    check(fresh.takeHead(job.id), "oversized head can be popped");
    check(fresh.isEmpty() && fresh.pendingBytes() == 0, "oversized queue becomes idle after pop");

    const QByteArray exactBudget(int(SerialWriteQueue::MaxBytes), 'e');
    check(fresh.enqueue(exactBudget, false, false), "empty queue accepts exactly 1 MiB");
    check(!fresh.enqueue(QByteArray(1, 'z'), false, false),
          "next byte is rejected at exact 1 MiB budget");
}

void testQueueClear()
{
    SerialWriteQueue queue;
    check(queue.enqueue(QByteArray("one"), true, false), "enqueue before clear 1");
    check(queue.enqueue(QByteArray("two"), false, true), "enqueue before clear 2");
    queue.clear();
    check(queue.isEmpty() && queue.itemCount() == 0 && queue.pendingBytes() == 0,
          "clear drops items and resets pending bytes");
    check(queue.enqueue(QByteArray("three"), false, false), "queue accepts data after clear");
}

void testControllerRejectsWhenClosed()
{
    SerialController serial;
    check(serial.txIdle(), "new controller is tx idle");
    check(serial.pendingTxItems() == 0 && serial.pendingTxBytes() == 0,
          "new controller has no pending tx");
    check(serial.enqueueTx(QByteArray("data"), true, false) == 0,
          "closed controller rejects async enqueue");
    check(serial.txIdle() && serial.pendingTxItems() == 0 && serial.pendingTxBytes() == 0,
          "rejected enqueue does not change controller queue state");
}

void testControllerCapacityAndClose()
{
    {
        SerialController serial;
        serial.setSimulatedOpenForTest(true);
        check(serial.enqueueTx(QByteArray(), true, false) == 0,
              "controller rejects empty async payload");
        int accepted = 0;
        for (int index = 0; index < SerialController::TxQueueMaxItems; ++index) {
            if (serial.enqueueTx(QByteArray(1, char('a' + index % 26)), false, false) == 1) {
                ++accepted;
            }
        }
        check(accepted == SerialController::TxQueueMaxItems,
              "controller accepts 1024 one-byte async items");
        check(!serial.txIdle(), "controller is busy with queued async items");
        check(serial.pendingTxItems() == SerialController::TxQueueMaxItems,
              "controller reports 1024 pending async items");
        check(serial.pendingTxBytes() == SerialController::TxQueueMaxItems,
              "controller reports pending async bytes");
        check(serial.enqueueTx(QByteArray(1, 'z'), false, false) == 0,
              "controller rejects 1025th async item");
        check(serial.close(), "close returns true when the port is not physically open");
        check(serial.txIdle() && serial.pendingTxItems() == 0 && serial.pendingTxBytes() == 0,
              "close clears queued async items");
        check(serial.enqueueTx(QByteArray("after"), false, false) == 0,
              "controller rejects async enqueue after close");
    }
    {
        SerialController serial;
        serial.setSimulatedOpenForTest(true);
        const QByteArray oversized(int(SerialController::TxQueueMaxBytes) + 1, 'o');
        check(serial.enqueueTx(oversized, true, true) == oversized.size(),
              "controller accepts one oversized payload when queue is empty");
        check(serial.pendingTxItems() == 1 && serial.pendingTxBytes() == oversized.size(),
              "controller counts oversized payload fully");
        check(serial.enqueueTx(QByteArray(1, 'x'), false, false) == 0,
              "controller rejects next payload after oversized payload");
        check(serial.close() && serial.txIdle() && serial.pendingTxItems() == 0
                  && serial.pendingTxBytes() == 0,
              "oversized payload cleared by close");
    }
}

void testControllerExclusiveStopsQueue()
{
    SerialController serial;
    serial.setSimulatedOpenForTest(true);
    check(serial.enqueueTx(QByteArray("queued-1"), true, false) == 8, "enqueue before exclusive 1");
    check(serial.enqueueTx(QByteArray("queued-2"), false, true) == 8, "enqueue before exclusive 2");
    check(serial.pendingTxItems() == 2, "two async items pending before exclusive");

    bool operationRan = false;
    bool operationOnPortThread = false;
    QThread *operationThread = nullptr;
    const bool executed = serial.executeExclusive([&](QSerialPort *port) {
        operationRan = port != nullptr;
        operationThread = QThread::currentThread();
        operationOnPortThread = operationThread != QCoreApplication::instance()->thread();
    });
    check(executed && operationRan, "executeExclusive runs the operation");
    check(operationOnPortThread, "executeExclusive callback runs outside the UI thread");
    check(serial.txIdle() && serial.pendingTxItems() == 0 && serial.pendingTxBytes() == 0,
          "executeExclusive stops and clears the async queue before running");
    check(serial.enqueueTx(QByteArray("after"), false, false) == 5,
          "async enqueue works again after exclusive completes");
    check(serial.close() && serial.txIdle(), "close clears post-exclusive async item");
}

void testControllerEnqueueRejectedDuringExclusive()
{
    SerialController serial;
    serial.setSimulatedOpenForTest(true);
    check(serial.enqueueTx(QByteArray("pre"), false, false) == 3, "enqueue before concurrent exclusive");

    std::mutex mutex;
    std::condition_variable condition;
    bool entered = false;
    bool release = false;
    bool ran = false;
    std::atomic_bool executed{false};
    std::thread worker([&]() {
        const bool ok = serial.executeExclusive([&](QSerialPort *) {
            {
                const std::lock_guard<std::mutex> lock(mutex);
                entered = true;
            }
            condition.notify_all();
            std::unique_lock<std::mutex> lock(mutex);
            condition.wait(lock, [&]() { return release; });
            ran = true;
        });
        executed.store(ok);
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        check(condition.wait_for(lock, std::chrono::seconds(3), [&]() { return entered; }),
              "exclusive callback entered");
    }
    const qint64 rejected = serial.enqueueTx(QByteArray("blocked"), true, false);
    check(rejected == 0, "async enqueue is rejected while exclusive callback is running");
    check(serial.txIdle() && serial.pendingTxItems() == 0,
          "exclusive callback owns the port with an empty async queue");
    {
        const std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    condition.notify_all();
    worker.join();
    check(ran && executed.load(), "exclusive callback finished and executeExclusive returned true");
    check(serial.enqueueTx(QByteArray("resumed"), false, false) == 7,
          "async enqueue accepted after exclusive callback finishes");
    check(serial.close() && serial.txIdle(), "close clears resumed item");
}

void testControllerNestedExclusive()
{
    SerialController serial;
    serial.setSimulatedOpenForTest(true);
    check(serial.enqueueTx(QByteArray("outer"), false, false) == 5, "enqueue before nested exclusive");
    bool innerRan = false;
    bool outerRan = false;
    const bool executed = serial.executeExclusive([&](QSerialPort *) {
        outerRan = true;
        const bool inner = serial.executeExclusive([&](QSerialPort *) {
            innerRan = true;
        });
        check(inner, "nested executeExclusive returns true");
    });
    check(executed && outerRan && innerRan, "nested executeExclusive does not deadlock");
    check(serial.txIdle() && serial.pendingTxItems() == 0,
          "nested exclusive leaves the async queue stopped");
    check(serial.close(), "close after nested exclusive");
}

void testControllerConcurrentEnqueue()
{
    SerialController serial;
    serial.setSimulatedOpenForTest(true);
    constexpr int ThreadCount = 4;
    constexpr int AttemptsPerThread = 400;
    std::atomic<int> accepted{0};
    std::vector<std::thread> threads;
    threads.reserve(ThreadCount);
    for (int threadIndex = 0; threadIndex < ThreadCount; ++threadIndex) {
        threads.emplace_back([&, threadIndex]() {
            for (int index = 0; index < AttemptsPerThread; ++index) {
                const QByteArray payload(1, char('A' + (threadIndex + index) % 26));
                if (serial.enqueueTx(payload, false, false) == 1) {
                    accepted.fetch_add(1);
                }
            }
        });
    }
    for (std::thread &thread : threads) {
        thread.join();
    }
    check(accepted.load() == SerialController::TxQueueMaxItems,
          "concurrent enqueue admits exactly 1024 items");
    check(serial.pendingTxItems() == SerialController::TxQueueMaxItems,
          "concurrent enqueue leaves exactly 1024 pending items");
    check(serial.pendingTxBytes() == SerialController::TxQueueMaxItems,
          "concurrent enqueue pending bytes match admitted items");
    check(serial.close() && serial.txIdle() && serial.pendingTxBytes() == 0,
          "close clears concurrently enqueued items");
}

void testControllerDestructorWithPending()
{
    QElapsedTimer timer;
    timer.start();
    {
        SerialController serial;
        serial.setSimulatedOpenForTest(true);
        check(serial.enqueueTx(QByteArray(4096, 'p'), true, true) == 4096,
              "enqueue before destructor");
        check(!serial.txIdle(), "controller busy before destructor");
    }
    check(timer.elapsed() < 5000, "destructor with pending async tx finishes without hanging");
}

void testAsyncOpenFailure()
{
    SerialController controller;
    int completions = 0;
    quint64 finishedId = 0;
    bool finishedOk = true;
    QString finishedMessage;
    QObject::connect(&controller, &SerialController::openFinished,
                     [&](quint64 id, bool ok, const QString &message) {
                         ++completions;
                         finishedId = id;
                         finishedOk = ok;
                         finishedMessage = message;
                     });
    const quint64 requestId =
        controller.beginOpen(QStringLiteral("COM_DOES_NOT_EXIST_234"), 115200, 8,
                             QStringLiteral("N"), QStringLiteral("1"));
    check(requestId != 0, "async open returns a request id");
    check(waitFor([&]() { return completions > 0; }, 3000),
          "async open reports failure for a missing port");
    check(completions == 1 && finishedId == requestId && !finishedOk
              && finishedMessage.startsWith(QStringLiteral("打开失败")),
          "async open failure carries the request id and error message");
    check(!controller.isOpenThreadSafe(), "failed async open leaves controller closed");
}

}

int main(int argc, char *argv[])
{
    QCoreApplication application(argc, argv);
    testQueueFifoAndMetadata();
    testQueueItemLimit();
    testQueueByteLimitAndOversizedHead();
    testQueueClear();
    testControllerRejectsWhenClosed();
    testControllerCapacityAndClose();
    testControllerExclusiveStopsQueue();
    testControllerEnqueueRejectedDuringExclusive();
    testControllerNestedExclusive();
    testControllerConcurrentEnqueue();
    testControllerDestructorWithPending();
    testAsyncOpenFailure();
    QCoreApplication::processEvents();
    std::fprintf(stderr, "[serial-tx-queue] pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
