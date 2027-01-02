#include "net/task_queue.h"

#include <utility>

namespace xrtc {

TaskQueue::TaskQueue() : state_(std::make_shared<State>()) {
    worker_ = std::thread([state = state_]() { Run(state); });
}

TaskQueue::~TaskQueue() {
    Stop();
}

void TaskQueue::Post(std::function<void()> task) {
    if (!task) return;
    const auto state = state_;
    if (!state) return;
    {
        std::lock_guard<std::mutex> lk(state->mu);
        if (state->stopping) return;
        state->tasks.push_back(std::move(task));
    }
    state->cv.notify_one();
}

void TaskQueue::Stop() {
    std::lock_guard<std::mutex> stop_lk(stop_mu_);
    const auto state = state_;
    if (!state) return;
    {
        std::lock_guard<std::mutex> lk(state->mu);
        state->stopping = true;
    }
    state->cv.notify_all();
    if (worker_.joinable()) {
        // 用户回调运行在 worker_ 上；回调中允许关闭 PeerConnection。
        // 此时不能 join 当前线程；detach 后由 worker 在当前任务返回时自行退出。
        if (worker_.get_id() == std::this_thread::get_id()) {
            // Run 持有 state 的共享引用；即使调用者在回调中销毁 TaskQueue，
            // worker 也会安全地在当前任务返回后退出。
            worker_.detach();
            return;
        }
        worker_.join();
    }
}

void TaskQueue::Run(const std::shared_ptr<State>& state) {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lk(state->mu);
            state->cv.wait(lk, [&state]() {
                return state->stopping || !state->tasks.empty();
            });
            if (state->stopping && state->tasks.empty()) {
                return;
            }
            task = std::move(state->tasks.front());
            state->tasks.pop_front();
        }
        task();
    }
}

}  // namespace xrtc
