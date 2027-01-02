#ifndef XRTC_COMMON_TASK_QUEUE_H_
#define XRTC_COMMON_TASK_QUEUE_H_

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <memory>
#include <thread>

namespace xrtc {

/// @brief 串行执行异步任务的单工作线程队列。
///
/// Post 可多线程调用。Stop 会拒绝后续任务，并排空调用前已入队任务后再返回。
class TaskQueue {
 public:
    TaskQueue();
    ~TaskQueue();

    TaskQueue(const TaskQueue&) = delete;
    TaskQueue& operator=(const TaskQueue&) = delete;

    /// @brief 提交任务；队列停止后任务被忽略。
    void Post(std::function<void()> task);
    /// @brief 停止接收任务、排空队列并等待工作线程退出。
    void Stop();

 private:
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::function<void()>> tasks;
        bool stopping = false;
    };

    static void Run(const std::shared_ptr<State>& state);

    std::shared_ptr<State> state_;
    std::mutex stop_mu_;
    std::thread worker_;
};

}  // namespace xrtc

#endif  // XRTC_COMMON_TASK_QUEUE_H_
