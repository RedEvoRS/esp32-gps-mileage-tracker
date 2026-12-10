#pragma once
#include "arduino_stub.h"
#include "devices.h"
#include "protocol.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace emu {

class Scheduler {
public:
    Scheduler();
    void init(int64_t bootUtcMs, double speed, ProtocolIO* protocol,
              std::function<void(const Command&)> onCommand,
              std::function<void()> onSaveRtcNoinit);
    void installHooks();

    uint64_t monoMs() const { return monoMs_; }
    int64_t worldUtcMs() const { return bootUtcMs_ + static_cast<int64_t>(monoMs_); }
    WorldClock clock() const { return WorldClock{monoMs_, worldUtcMs()}; }
    double speed() const { return speed_; }

    void setSpeed(double s);
    void scheduleAt(uint64_t atMonoMs, std::function<void()> fn);
    void enqueueCommand(Command cmd);
    void notifyEof();
    void delayMs(uint32_t ms);
    void yieldPoint();
    int semaphoreTake(SemaphoreHandle_t h, uint32_t waitMs);
    int semaphoreGive(SemaphoreHandle_t h);
    int createTask(void (*fn)(void*), const char* name, int stack, void* arg,
                   int prio, void* handle, int core);
    void onWatchdogConfig();
    void onWatchdogFeed();
    void requestLoopHang() { loopHang_.store(true); }
    bool loopHangRequested() const { return loopHang_.load(); }
    [[noreturn]] void exitBoard(const std::string& reason, int exitCode);

private:
    enum class TaskState { Running, Delayed, WaitingMutex };
    struct TaskSlot {
        bool active = false, hasMutexTimeout = false;
        TaskState state = TaskState::Delayed;
        uint64_t wakeMs = 0;
    };
    struct TimedEvent { uint64_t atMs = 0, seq = 0; std::function<void()> fn; };

    void scheduleNext(std::unique_lock<std::mutex>& lk, int prevCore);
    void drainWork(std::unique_lock<std::mutex>& lk);
    uint64_t earliestWakeLocked() const;
    int pickReadyTaskLocked() const;

    std::mutex mu_;
    std::condition_variable cv_;
    TaskSlot tasks_[2];
    int owner_ = 1, mutexOwner_ = -1;
    uint64_t monoMs_ = 0, paceMonoOrigin_ = 0, wdtLastFeedMs_ = 0, eventSeq_ = 0;
    int64_t bootUtcMs_ = 0;
    double speed_ = 1.0;
    std::chrono::steady_clock::time_point paceRealOrigin_;
    bool wdtArmed_ = false;
    uint32_t wdtTimeoutMs_ = 5000;
    std::deque<Command> liveCmds_;
    std::vector<TimedEvent> timedEvents_;
    ProtocolIO* protocol_ = nullptr;
    std::function<void(const Command&)> onCommand_;
    std::function<void()> onSaveRtcNoinit_;
    std::atomic<bool> exiting_{false}, loopHang_{false};
};

} // namespace emu
