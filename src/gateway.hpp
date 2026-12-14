#pragma once

#include "ome/accounts.hpp"
#include "ome/pipeline.hpp"
#include "ome/security_log.hpp"

#include <asio.hpp>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace ome {

class Gateway {
public:
    Gateway(asio::io_context& io, std::uint16_t port, const Accounts& accounts,
            Pipeline& pipeline, SecurityLog& security_log);

    std::uint16_t Port() const;
    void Start();
    void NotifyResults();

private:
    class Session;

    void Accept();
    void DispatchResults();
    bool Claim(Actor actor, const std::shared_ptr<Session>& session);
    void Release(const Session* session, const std::optional<Actor>& actor);
    std::shared_ptr<Session> Find(std::uint64_t participant);

    asio::io_context& io_;
    const Accounts& accounts_;
    Pipeline& pipeline_;
    SecurityLog& security_log_;
    const std::size_t max_pending_reply_bytes_;
    asio::ip::tcp::acceptor acceptor_;
    asio::strand<asio::io_context::executor_type> dispatcher_;
    std::atomic<bool> dispatch_scheduled_{false};
    static constexpr std::size_t max_pending_logins = 16;
    static constexpr std::size_t max_non_admin_sessions = 64;
    std::mutex sessions_mutex_;
    std::deque<std::shared_ptr<Session>> pending_logins_;
    std::unordered_map<std::uint64_t, std::weak_ptr<Session>> sessions_;
    std::size_t non_admin_sessions_ = 0;
    // Accessed only by dispatcher_. Weak references bind subscriptions to sockets.
    std::unordered_map<std::uint64_t, std::weak_ptr<Session>> subscribers_;
};

}  // namespace ome
