// 异步 DNS 解析器实现。
//
// 一个工作线程串行执行可能阻塞的 getaddrinfo，并将成功与失败结果按 host 缓存。
// 即使缓存命中也由该线程执行回调，从而向调用者提供一致的异步线程语义。

#include "net/dns_resolver.h"

#include <utility>

#include "net/logger.h"

namespace xrtc {

DnsResolver& DnsResolver::Instance() {
    static DnsResolver instance;
    return instance;
}

DnsResolver::DnsResolver()
    : state_(std::make_shared<State>()),
      worker_([state = state_]() { WorkerMain(state); }) {}

DnsResolver::~DnsResolver() {
    if (state_) {
        {
            std::lock_guard<std::mutex> lk(state_->mu);
            state_->stopping = true;
            // 丢弃未处理的请求，避免析构后回调触碰已销毁对象。
            state_->pending.clear();
        }
        state_->cv.notify_all();
    }
    // 不 join：worker 可能正阻塞在 getaddrinfo 中（弱网可达数十秒），
    // join 会卡住进程退出。分离线程，让它随进程结束；state 由 shared_ptr
    // 保活，worker 返回后检查 state->stopping 即安全退出。
    if (worker_.joinable()) {
        worker_.detach();
    }
}

void DnsResolver::Resolve(std::string host, std::uint16_t port,
                          ResolveCallback cb) {
    if (host.empty() || !cb || !state_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(state_->mu);
        if (state_->stopping) return;
        state_->pending.push_back(Request{std::move(host), port, std::move(cb)});
    }
    state_->cv.notify_one();
}

void DnsResolver::PruneCacheLocked(State* state,
                                   std::chrono::steady_clock::time_point now) {
    for (auto it = state->cache.begin(); it != state->cache.end();) {
        if (it->second.expires_at <= now) {
            it = state->cache.erase(it);
        } else {
            ++it;
        }
    }
    while (state->cache.size() >= kMaxDnsCacheEntries) {
        auto oldest = state->cache.begin();
        for (auto it = std::next(oldest); it != state->cache.end(); ++it) {
            if (it->second.expires_at < oldest->second.expires_at) {
                oldest = it;
            }
        }
        state->cache.erase(oldest);
    }
}

void DnsResolver::WorkerMain(std::shared_ptr<State> state) {
    for (;;) {
        Request req;
        std::unique_lock<std::mutex> lk(state->mu);
        state->cv.wait(lk, [&state]() {
            return state->stopping || !state->pending.empty();
        });
        if (state->stopping) return;
        req = std::move(state->pending.front());
        state->pending.pop_front();
        lk.unlock();

        const auto now = std::chrono::steady_clock::now();

        // 缓存命中（含负缓存）：锁内复制结果，锁外回调（回调可能重入
        // Resolve()，持锁调用会死锁）。
        {
            bool cache_hit = false;
            bool cache_ok = false;
            SocketAddress cache_addr;
            {
                std::lock_guard<std::mutex> cl(state->mu);
                if (state->stopping) return;  // 解析器已析构，不得调用回调
                const auto it = state->cache.find(req.host);
                if (it != state->cache.end()) {
                    if (it->second.expires_at > now) {
                        cache_hit = true;
                        cache_ok = it->second.ok;
                        cache_addr = it->second.addr;
                        cache_addr.port = req.port;
                    } else {
                        state->cache.erase(it);
                    }
                }
            }
            if (cache_hit) {
                req.cb(cache_ok, cache_addr);
                continue;
            }
        }

        SocketAddress addr;
        bool ok = false;
        if (ParseIpAddress(req.host, &addr)) {
            // IP 字面量：无需 DNS。
            addr.port = req.port;
            ok = true;
        } else {
            ok = ResolveHostname(req.host, req.port, &addr);
            if (!ok) {
                XRTC_LOGW("dns: resolve %s failed", req.host.c_str());
            }
        }

        // getaddrinfo 返回时解析器可能已析构（线程已分离）：通过共享 state
        // 安全检查 stopping，已停止则直接退出，不写缓存也不触发回调。
        {
            std::lock_guard<std::mutex> cl(state->mu);
            if (state->stopping) return;
            if (state->cache.find(req.host) == state->cache.end()) {
                PruneCacheLocked(state.get(), now);
            }
            state->cache[req.host] = CacheEntry{ok, addr, now + kDnsCacheTtl};
        }
        req.cb(ok, addr);
    }
}

}  // namespace xrtc
