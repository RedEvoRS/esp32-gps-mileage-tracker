#include "scheduler.h"
#include "esp_task_wdt.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace emu {

namespace {
thread_local int tl_coreId = 1;
Scheduler* g_sched = nullptr;
} // namespace

Scheduler::Scheduler() {
    tasks_[1].active = true;
    tasks_[1].state = TaskState::Running;
    paceRealOrigin_ = std::chrono::steady_clock::now();
}

void Scheduler::init(int64_t bootUtcMs, double speed, ProtocolIO* protocol,
                     std::function<void(const Command&)> onCommand,
                     std::function<void()> onSaveRtcNoinit) {
    bootUtcMs_ = bootUtcMs;
    speed_ = std::max(0.0, speed);
    protocol_ = protocol;
    onCommand_ = std::move(onCommand);
    onSaveRtcNoinit_ = std::move(onSaveRtcNoinit);
    monoMs_ = paceMonoOrigin_ = 0;
    g_millis = 0;
    tl_coreId = g_currentCore = owner_ = 1;
    paceRealOrigin_ = std::chrono::steady_clock::now();
    g_sched = this;
}

void Scheduler::installHooks() {
    g_coreIdHook = []() { return tl_coreId; };
    g_delayHook = [](uint32_t ms) { if (g_sched) g_sched->delayMs(ms); };
    g_vTaskDelayImpl = [](uint32_t ms) { if (g_sched) g_sched->delayMs(ms); };
    g_semaphoreTakeImpl = [](SemaphoreHandle_t h, uint32_t w) { return g_sched ? g_sched->semaphoreTake(h, w) : 1; };
    g_semaphoreGiveImpl = [](SemaphoreHandle_t h) { return g_sched ? g_sched->semaphoreGive(h) : 1; };
    g_taskCreateHook = [](void (*fn)(void*), const char* n, int s, void* a, int p, void* h, int c) {
        return g_sched ? g_sched->createTask(fn, n, s, a, p, h, c) : pdPASS;
    };
    g_watchdog.onFeed = []() { if (g_sched) g_sched->onWatchdogFeed(); };
    g_watchdog.onConfig = []() { if (g_sched) g_sched->onWatchdogConfig(); };
}

void Scheduler::setSpeed(double s) {
    std::lock_guard<std::mutex> lk(mu_);
    speed_ = std::max(0.0, s);
    paceRealOrigin_ = std::chrono::steady_clock::now();
    paceMonoOrigin_ = monoMs_;
    cv_.notify_all();
}

void Scheduler::scheduleAt(uint64_t atMonoMs, std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(mu_);
    timedEvents_.push_back(TimedEvent{atMonoMs, ++eventSeq_, std::move(fn)});
    cv_.notify_all();
}

void Scheduler::enqueueCommand(Command cmd) {
    std::lock_guard<std::mutex> lk(mu_);
    if (cmd.hasAt) {
        uint64_t at = cmd.atMs;
        timedEvents_.push_back(TimedEvent{at, ++eventSeq_, [this, c = std::move(cmd)]() {
            if (onCommand_) onCommand_(c);
        }});
    } else {
        liveCmds_.push_back(std::move(cmd));
    }
    cv_.notify_all();
}

void Scheduler::notifyEof() {
    Command q;
    q.cmd = "quit";
    enqueueCommand(std::move(q));
}

void Scheduler::onWatchdogConfig() {
    wdtArmed_ = loopTaskWDTEnabled && g_watchdog.initialized && g_watchdog.config.trigger_panic;
    wdtTimeoutMs_ = g_watchdog.config.timeout_ms;
    wdtLastFeedMs_ = monoMs_;
}

void Scheduler::onWatchdogFeed() { wdtLastFeedMs_ = monoMs_; }

[[noreturn]] void Scheduler::exitBoard(const std::string& reason, int exitCode) {
    bool expected = false;
    if (!exiting_.compare_exchange_strong(expected, true)) {
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (onSaveRtcNoinit_) onSaveRtcNoinit_();
    if (protocol_) {
        protocol_->flushSerial(monoMs_, worldUtcMs());
        protocol_->emitExit(reason, monoMs_, worldUtcMs());
    }
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(exitCode);
}

int Scheduler::createTask(void (*fn)(void*), const char*, int, void* arg, int, void*, int core) {
    if (core != 0) return 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        tasks_[0] = TaskSlot{true, false, TaskState::Delayed, monoMs_};
    }
    std::thread([this, fn, arg]() {
        tl_coreId = 0;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this]() { return owner_ == 0 || exiting_.load(); });
        }
        if (exiting_.load()) return;
        fn(arg);
        std::unique_lock<std::mutex> lk(mu_);
        tasks_[0].active = false;
        scheduleNext(lk, 0);
    }).detach();
    return pdPASS;
}

int Scheduler::semaphoreTake(SemaphoreHandle_t, uint32_t waitMs) {
    const int me = tl_coreId;
    if (mutexOwner_ == -1) { mutexOwner_ = me; g_lockDepth = 1; return 1; }
    if (mutexOwner_ == me) { std::fprintf(stderr, "FATAL: re-entrant FS_LOCK\n"); exitBoard("error", 3); }
    if (waitMs == 0) return 0;

    std::unique_lock<std::mutex> lk(mu_);
    tasks_[me].state = TaskState::WaitingMutex;
    tasks_[me].hasMutexTimeout = (waitMs != portMAX_DELAY);
    tasks_[me].wakeMs = tasks_[me].hasMutexTimeout ? monoMs_ + waitMs : UINT64_MAX;
    scheduleNext(lk, me);
    lk.unlock();
    if (mutexOwner_ == -1) { mutexOwner_ = me; g_lockDepth = 1; return 1; }
    return 0;
}

int Scheduler::semaphoreGive(SemaphoreHandle_t) {
    const int me = tl_coreId;
    if (mutexOwner_ != me || g_lockDepth != 1) { std::fprintf(stderr, "FATAL: FS_UNLOCK without lock\n"); exitBoard("error", 3); }
    mutexOwner_ = -1;
    g_lockDepth = 0;
    std::lock_guard<std::mutex> lk(mu_);
    auto& other = tasks_[1 - me];
    if (other.active && other.state == TaskState::WaitingMutex) {
        other.state = TaskState::Delayed;
        other.wakeMs = monoMs_;
        other.hasMutexTimeout = false;
    }
    return 1;
}

void Scheduler::delayMs(uint32_t ms) {
    const int me = tl_coreId;
    std::unique_lock<std::mutex> lk(mu_);
    tasks_[me].state = TaskState::Delayed;
    tasks_[me].wakeMs = monoMs_ + ms;
    tasks_[me].hasMutexTimeout = false;
    scheduleNext(lk, me);
}

void Scheduler::yieldPoint() {
    const int me = tl_coreId;
    std::unique_lock<std::mutex> lk(mu_);
    const auto& other = tasks_[1 - me];
    bool due = !liveCmds_.empty() ||
               (other.active && other.state == TaskState::Delayed && other.wakeMs <= monoMs_) ||
               std::any_of(timedEvents_.begin(), timedEvents_.end(),
                           [this](const TimedEvent& e) { return e.atMs <= monoMs_; });
    if (!due) return;
    tasks_[me].state = TaskState::Delayed;
    tasks_[me].wakeMs = monoMs_;
    tasks_[me].hasMutexTimeout = false;
    scheduleNext(lk, me);
}

void Scheduler::drainWork(std::unique_lock<std::mutex>& lk) {
    for (;;) {
        if (!liveCmds_.empty()) {
            Command cmd = std::move(liveCmds_.front());
            liveCmds_.pop_front();
            lk.unlock();
            if (onCommand_) onCommand_(cmd);
            lk.lock();
            continue;
        }
        auto best = timedEvents_.end();
        for (auto it = timedEvents_.begin(); it != timedEvents_.end(); ++it) {
            if (it->atMs <= monoMs_ &&
                (best == timedEvents_.end() || it->atMs < best->atMs ||
                 (it->atMs == best->atMs && it->seq < best->seq))) {
                best = it;
            }
        }
        if (best == timedEvents_.end()) break;
        auto fn = std::move(best->fn);
        timedEvents_.erase(best);
        lk.unlock();
        if (fn) fn();
        lk.lock();
    }
}

uint64_t Scheduler::earliestWakeLocked() const {
    uint64_t next = UINT64_MAX;
    for (const auto& t : tasks_) {
        if (!t.active) continue;
        if (t.state == TaskState::Delayed) next = std::min(next, t.wakeMs);
        else if (t.state == TaskState::WaitingMutex) {
            if (mutexOwner_ == -1) next = std::min(next, monoMs_);
            else if (t.hasMutexTimeout) next = std::min(next, t.wakeMs);
        }
    }
    for (const auto& e : timedEvents_) next = std::min(next, e.atMs);
    if (wdtArmed_) next = std::min(next, wdtLastFeedMs_ + wdtTimeoutMs_);
    return next;
}

int Scheduler::pickReadyTaskLocked() const {
    for (int core : {1, 0}) {
        const auto& t = tasks_[core];
        if (!t.active) continue;
        if (t.state == TaskState::Delayed && t.wakeMs <= monoMs_) return core;
        if (t.state == TaskState::WaitingMutex &&
            (mutexOwner_ == -1 || (t.hasMutexTimeout && t.wakeMs <= monoMs_))) return core;
    }
    return -1;
}

void Scheduler::scheduleNext(std::unique_lock<std::mutex>& lk, int prevCore) {
    owner_ = -1;
    for (;;) {
        drainWork(lk);
        if (wdtArmed_ && monoMs_ >= wdtLastFeedMs_ + wdtTimeoutMs_) {
            lk.unlock();
            exitBoard("wdt", 12);
        }
        int ready = pickReadyTaskLocked();
        if (ready >= 0) {
            owner_ = ready;
            tasks_[ready].state = TaskState::Running;
            g_currentCore = ready;
            g_millis = static_cast<uint32_t>(monoMs_);
            if (ready == prevCore) return;
            cv_.notify_all();
            cv_.wait(lk, [this, prevCore]() { return owner_ == prevCore || exiting_.load(); });
            if (exiting_.load()) {
                lk.unlock();
                for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            return;
        }
        uint64_t targetMs = earliestWakeLocked();
        if (targetMs == UINT64_MAX) {
            lk.unlock();
            std::fprintf(stderr, "FATAL: scheduler deadlock\n");
            exitBoard("error", 3);
        }
        targetMs = std::max(targetMs, monoMs_);
        if (targetMs > monoMs_ && speed_ > 0.0) {
            double waitMsReal = static_cast<double>(targetMs - paceMonoOrigin_) / speed_;
            auto realTarget = paceRealOrigin_ +
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double, std::milli>(waitMsReal));
            if (realTarget > std::chrono::steady_clock::now()) {
                bool early = cv_.wait_until(lk, realTarget, [this]() {
                    return !liveCmds_.empty() || exiting_.load();
                });
                if (early && !exiting_.load()) {
                    double realElapsed = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - paceRealOrigin_).count();
                    uint64_t approx = paceMonoOrigin_ +
                        static_cast<uint64_t>(std::max(0.0, realElapsed * speed_));
                    monoMs_ = std::max(monoMs_, std::min(approx, targetMs));
                    g_millis = static_cast<uint32_t>(monoMs_);
                    continue;
                }
            }
        }
        monoMs_ = targetMs;
        g_millis = static_cast<uint32_t>(monoMs_);
    }
}

} // namespace emu
