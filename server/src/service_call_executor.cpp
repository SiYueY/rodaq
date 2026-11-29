#include "service_call_executor.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <system_error>
#include <utility>

namespace rodaq::server {

struct ControlExecutor::TaskItem {
    std::chrono::steady_clock::time_point deadline;
    std::function<void(const std::function<bool()>& try_claim_response)> work;
    std::function<void()> on_timeout;
    std::mutex state_mutex;
    bool admitted{false};
    bool started{false};
    bool completed{false};
    bool timed_out{false};
    bool response_claimed{false};
    bool cancelled_before_start{false};
};

struct ControlExecutor::SharedState {
    std::uint32_t worker_count{2};
    std::uint32_t max_queue{64};
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::condition_variable idle_cv;
    std::deque<std::shared_ptr<TaskItem>> queue;
    std::uint64_t active{0};
    ControlMetrics stats;
    std::atomic<bool> stopping{false};
    std::vector<std::thread> workers;
};

ControlExecutor::ControlExecutor(ExecutionConfig config)
: config_(config), state_(std::make_shared<SharedState>()) {}

ControlExecutor::~ControlExecutor() noexcept {
    if (!stopped_) {
        (void)shutdown(std::chrono::steady_clock::now() + std::chrono::seconds{5});
    }
}

Result<std::unique_ptr<ControlExecutor>> ControlExecutor::create(const ExecutionConfig& config) {
    try {
        std::unique_ptr<ControlExecutor> exec(new ControlExecutor(config));
        exec->state_->worker_count = config.control_workers;
        exec->state_->max_queue = config.control_queue;
        exec->state_->workers.reserve(config.control_workers);
        for (std::uint32_t i = 0; i < config.control_workers; ++i) {
            exec->state_->workers.emplace_back([st = exec->state_] { worker_loop(st); });
        }
        exec->timer_thread_ = std::thread([raw = exec.get()] { raw->timer_loop(); });
        return exec;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, "failed to allocate ControlExecutor");
    } catch (const std::system_error&) {
        return Status(StatusCode::ResourceExhausted, "failed to start ControlExecutor threads");
    }
}

void ControlExecutor::set_submit_fault_for_test(SubmitFaultPoint point) noexcept {
    test_fault_.store(point, std::memory_order_release);
}

ExecutorSubmitResult ControlExecutor::submit(
    std::chrono::nanoseconds observer_timeout,
    std::function<void(const std::function<bool()>& try_claim_response)> work,
    std::function<void()> on_timeout) {
    if (stopping_.load(std::memory_order_acquire)) {
        return {false, CallAdmissionFailure::ShuttingDown};
    }

    std::shared_ptr<TaskItem> item;
    bool timer_registered = false;
    auto rollback_timer = [&]() noexcept {
        if (!item) {
            return;
        }
        {
            std::lock_guard<std::mutex> slock(item->state_mutex);
            item->cancelled_before_start = true;
            item->completed = true;
            item->response_claimed = true;
        }
        if (timer_registered) {
            std::lock_guard<std::mutex> tlock(timer_mutex_);
            pending_timers_.erase(
                std::remove(pending_timers_.begin(), pending_timers_.end(), item),
                pending_timers_.end());
        }
    };

    try {
        item = std::make_shared<TaskItem>();
        item->deadline = std::chrono::steady_clock::now() + observer_timeout;
        item->work = std::move(work);
        item->on_timeout = std::move(on_timeout);

        // Fast-path saturation/shutdown rejection before touching timer state.
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->stopping) {
                return {false, CallAdmissionFailure::ShuttingDown};
            }
            if (state_->queue.size() >= state_->max_queue) {
                ++state_->stats.rejected;
                return {false, CallAdmissionFailure::GlobalSaturation};
            }
        }

        // Stage 1: register timer entry while item->admitted == false so timer_loop
        // cannot expire it until queue admission commits. Any allocation failure here
        // happens before any worker can observe the item.
        if (item->on_timeout) {
            std::lock_guard<std::mutex> tlock(timer_mutex_);
            auto expected = SubmitFaultPoint::TimerRegister;
            if (test_fault_.compare_exchange_strong(
                    expected, SubmitFaultPoint::None, std::memory_order_acq_rel)) {
                throw std::bad_alloc();
            }
            pending_timers_.push_back(item);
            timer_registered = true;
        }

        // Stage 2: enqueue work and atomically flip item->admitted = true under
        // state_->mutex. No allocation occurs after the commit point.
        std::optional<CallAdmissionFailure> rejection;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->stopping) {
                rejection = CallAdmissionFailure::ShuttingDown;
            } else if (state_->queue.size() >= state_->max_queue) {
                ++state_->stats.rejected;
                rejection = CallAdmissionFailure::GlobalSaturation;
            } else {
                auto expected = SubmitFaultPoint::QueuePush;
                if (test_fault_.compare_exchange_strong(
                        expected, SubmitFaultPoint::None, std::memory_order_acq_rel)) {
                    throw std::bad_alloc();
                }
                state_->queue.push_back(item);
                {
                    std::lock_guard<std::mutex> slock(item->state_mutex);
                    item->admitted = true;
                }
                state_->stats.queued = state_->queue.size();
                state_->stats.high_water_queued =
                    std::max(state_->stats.high_water_queued, state_->stats.queued);
            }
        }
        if (rejection) {
            rollback_timer();
            return {false, *rejection};
        }
        state_->cv.notify_one();
        if (timer_registered) {
            std::lock_guard<std::mutex> tlock(timer_mutex_);
            timer_cv_.notify_one();
        }
        return {true, CallAdmissionFailure::GlobalSaturation};
    } catch (const std::bad_alloc&) {
        rollback_timer();
        return {false, CallAdmissionFailure::GlobalSaturation};
    }
}

void ControlExecutor::worker_loop(const std::shared_ptr<SharedState>& state) {
    for (;;) {
        std::shared_ptr<TaskItem> item;
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait(lock, [&] { return state->stopping || !state->queue.empty(); });
            if (state->queue.empty()) {
                if (state->stopping) {
                    break;
                }
                continue;
            }
            item = std::move(state->queue.front());
            state->queue.pop_front();
            state->stats.queued = state->queue.size();
            ++state->active;
            state->stats.active = state->active;
            state->stats.high_water_active =
                std::max(state->stats.high_water_active, state->stats.active);
        }

        bool should_run = true;
        std::function<void()> immediate_timeout_cb;
        {
            std::lock_guard<std::mutex> slock(item->state_mutex);
            if (item->timed_out || item->cancelled_before_start ||
                std::chrono::steady_clock::now() >= item->deadline) {
                should_run = false;
                if (!item->response_claimed) {
                    item->timed_out = true;
                    item->response_claimed = true;
                    immediate_timeout_cb = std::move(item->on_timeout);
                }
                item->completed = true;
            } else {
                item->started = true;
            }
        }

        if (should_run && item->work) {
            auto try_claim = [item, state]() -> bool {
                std::function<void()> expired;
                {
                    std::lock_guard<std::mutex> slock(item->state_mutex);
                    if (item->response_claimed) {
                        return false;
                    }
                    item->response_claimed = true;
                    if (!state->stopping.load(std::memory_order_acquire) &&
                        std::chrono::steady_clock::now() < item->deadline) {
                        return true;
                    }
                    item->timed_out = true;
                    expired = std::move(item->on_timeout);
                }
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    ++state->stats.timed_out;
                }
                if (expired) {
                    expired();
                }
                return false;
            };
            try {
                item->work(try_claim);
            } catch (...) {
            }
            bool was_late = false;
            {
                std::lock_guard<std::mutex> slock(item->state_mutex);
                item->completed = true;
                was_late = item->timed_out;
            }
            if (was_late) {
                std::lock_guard<std::mutex> llock(state->mutex);
                ++state->stats.late_completed;
            }
        } else if (immediate_timeout_cb) {
            {
                std::lock_guard<std::mutex> llock(state->mutex);
                ++state->stats.timed_out;
            }
            try {
                immediate_timeout_cb();
            } catch (...) {
            }
        }

        {
            std::lock_guard<std::mutex> lock(state->mutex);
            --state->active;
            state->stats.active = state->active;
            if (state->active == 0 && state->queue.empty()) {
                state->idle_cv.notify_all();
            }
        }
    }
}

void ControlExecutor::timer_loop() {
    std::unique_lock<std::mutex> lock(timer_mutex_);
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        const bool stopping = stopping_.load(std::memory_order_acquire);
        auto next_wake = now + std::chrono::milliseconds{25};
        std::function<void()> callback;
        for (auto it = pending_timers_.begin(); it != pending_timers_.end();) {
            const auto item = *it;
            bool erase = false;
            {
                std::lock_guard<std::mutex> slock(item->state_mutex);
                if (item->completed || item->response_claimed || (stopping && !item->admitted)) {
                    erase = true;
                } else if (item->admitted && (stopping || now >= item->deadline)) {
                    item->timed_out = true;
                    item->response_claimed = true;
                    callback = std::move(item->on_timeout);
                    erase = true;
                } else if (item->admitted) {
                    next_wake = std::min(next_wake, item->deadline);
                }
            }
            it = erase ? pending_timers_.erase(it) : std::next(it);
            if (callback) {
                break;
            }
        }
        if (callback) {
            // Move one observer at a time. Expiry and shutdown must not depend
            // on allocation or call transport code under executor state locks.
            lock.unlock();
            {
                std::lock_guard<std::mutex> llock(state_->mutex);
                ++state_->stats.timed_out;
            }
            try {
                callback();
            } catch (...) {
            }
            lock.lock();
            continue;
        }
        if (stopping) {
            break;
        }
        if (pending_timers_.empty()) {
            timer_cv_.wait(lock, [&] {
                return stopping_.load(std::memory_order_acquire) || !pending_timers_.empty();
            });
        } else {
            timer_cv_.wait_until(lock, next_wake);
        }
    }
}

Result<void> ControlExecutor::shutdown(std::chrono::steady_clock::time_point deadline) {
    if (stopped_) {
        return {};
    }
    stopping_.store(true, std::memory_order_release);
    std::vector<std::function<void()>> cancelled_cbs;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->stopping = true;
        while (!state_->queue.empty()) {
            auto item = std::move(state_->queue.front());
            state_->queue.pop_front();
            std::lock_guard<std::mutex> slock(item->state_mutex);
            item->cancelled_before_start = true;
            item->completed = true;
            if (!item->response_claimed && item->on_timeout) {
                item->response_claimed = true;
                cancelled_cbs.push_back(std::move(item->on_timeout));
            }
        }
        state_->stats.queued = 0;
        state_->cv.notify_all();
    }
    for (auto& cb : cancelled_cbs) {
        try {
            cb();
        } catch (...) {
        }
    }
    timer_cv_.notify_all();
    if (timer_thread_.joinable()) {
        timer_thread_.join();
    }

    bool settled = false;
    {
        std::unique_lock<std::mutex> lock(state_->mutex);
        settled = state_->idle_cv.wait_until(lock, deadline, [&] { return state_->active == 0; });
    }
    if (settled) {
        for (auto& w : state_->workers) {
            if (w.joinable()) {
                w.join();
            }
        }
        stopped_ = true;
        return {};
    }
    for (auto& w : state_->workers) {
        if (w.joinable()) {
            w.detach();
        }
    }
    stopped_ = true;
    return Status(StatusCode::DeadlineExceeded, "active Core call exceeded shutdown deadline");
}

ControlMetrics ControlExecutor::metrics() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->stats;
}

}  // namespace rodaq::server
