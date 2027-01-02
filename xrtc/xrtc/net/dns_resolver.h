#ifndef XRTC_NET_DNS_RESOLVER_H_
#define XRTC_NET_DNS_RESOLVER_H_

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "net/network.h"

namespace xrtc {

/// @brief 进程级异步 DNS 解析器。
///
/// 解析在专用工作线程执行，结果（含失败）缓存十分钟。所有回调也在该线程
/// 中调用，因此回调不得阻塞或重新等待该解析器。析构（进程退出时）不等待
/// worker：未完成的解析被放弃，回调可能因此不再触发，调用方需有超时/存活
/// 保护。
class DnsResolver {
 public:
    /// @brief DNS 解析完成回调；ok 为 false 时 addr 无效。
    using ResolveCallback =
        std::function<void(bool ok, const SocketAddress& addr)>;

    static DnsResolver& Instance();

    DnsResolver(const DnsResolver&) = delete;
    DnsResolver& operator=(const DnsResolver&) = delete;

    /// @brief 异步解析主机名或 IP 字面量。
    /// @param port 仅填入输出 SocketAddress，不参与 DNS 查询。
    /// @param cb 在解析工作线程调用的完成回调。
    void Resolve(std::string host, std::uint16_t port, ResolveCallback cb);

 private:
    DnsResolver();
    ~DnsResolver();

    static constexpr auto kDnsCacheTtl = std::chrono::minutes(10);
    static constexpr std::size_t kMaxDnsCacheEntries = 256;

    struct Request {
        std::string host;
        std::uint16_t port = 0;
        ResolveCallback cb;
    };
    struct CacheEntry {
        bool ok = false;
        SocketAddress addr;
        std::chrono::steady_clock::time_point expires_at;
    };
    // 共享状态由 shared_ptr 托管：析构分离 worker 时，正阻塞在 getaddrinfo
    // 中的后台线程返回后仍可安全加锁检查 stopping，不会触碰已销毁成员。
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<Request> pending;
        std::unordered_map<std::string, CacheEntry> cache;  // key = host
        bool stopping = false;
    };

    static void WorkerMain(std::shared_ptr<State> state);
    static void PruneCacheLocked(State* state,
                                 std::chrono::steady_clock::time_point now);

    std::shared_ptr<State> state_;
    std::thread worker_;
};

}  // namespace xrtc

#endif  // XRTC_NET_DNS_RESOLVER_H_
