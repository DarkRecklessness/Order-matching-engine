#include "gateway.hpp"

#include "message_rate.hpp"
#include "reply_budget.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace ome {

using asio::ip::tcp;
using namespace std::chrono_literals;

namespace {

std::size_t ReadTcpWriteBudget() {
    std::ifstream settings("/proc/sys/net/ipv4/tcp_wmem");
    std::size_t minimum{}, initial{}, maximum{};
    if (!(settings >> minimum >> initial >> maximum) ||
        maximum <= protocol::header_size + protocol::reply_size) {
        throw std::runtime_error("cannot read TCP write budget from net.ipv4.tcp_wmem");
    }
    return maximum;
}

}  // namespace

class Gateway::Session : public std::enable_shared_from_this<Session> {
public:
    Session(Gateway& gateway, tcp::socket socket)
        : gateway_(gateway), socket_(std::move(socket)), strand_(asio::make_strand(gateway.io_)),
          login_timer_(gateway.io_), reply_budget_(gateway.max_pending_reply_bytes_) {}

    void Start() {
        asio::dispatch(strand_, [self = shared_from_this()] {
            asio::error_code error;
            self->socket_.set_option(tcp::no_delay(true), error);
            if (error) {
                self->Close();
                return;
            }
            self->login_timer_.expires_after(5s);
            self->login_timer_.async_wait(asio::bind_executor(self->strand_, [self](asio::error_code ec) {
                if (!ec && !self->actor_) {
                    self->Close();
                }
            }));
            self->ReadHeader();
        });
    }

    void Deliver(protocol::OutboundMessage frame, bool completes_snapshot = false) {
        const auto* reply = std::get_if<protocol::ReplyFrame>(&frame);
        const auto size = reply ? reply->size : std::get<std::vector<std::uint8_t>>(frame).size();
        if (ReserveReply(size)) {
            asio::post(strand_, [self = shared_from_this(), frame = std::move(frame),
                                 size, completes_snapshot]() mutable {
                self->EnqueueReserved({std::move(frame), size, completes_snapshot});
            });
        }
    }

    std::uint64_t Id() const { return session_id_; }
    bool Closing() const { return closing_; }

    void EvictPendingLogin() {
        asio::post(strand_, [self = shared_from_this()] {
            self->Close();
            auto* gateway = &self->gateway_;
            asio::post(gateway->dispatcher_, [gateway] { gateway->Accept(); });
        });
    }

private:
    void ReadHeader() {
        if (closing_ || close_after_write_) {
            return;
        }
        asio::async_read(socket_, asio::buffer(header_), asio::bind_executor(strand_,
            [self = shared_from_this()](asio::error_code error, std::size_t) {
                if (error || self->closing_) {
                    self->Close();
                    return;
                }
                const auto header = protocol::DecodeHeader(self->header_);
                if (!header || header->size > self->body_.size()) {
                    self->Close();
                    return;
                }
                self->ReadBody(*header);
            }));
    }

    void ReadBody(protocol::Header header) {
        if (header.size == 0) {
            HandleFrame(header);
            return;
        }
        asio::async_read(socket_, asio::buffer(body_.data(), header.size), asio::bind_executor(strand_,
            [self = shared_from_this(), header](asio::error_code error, std::size_t) {
                if (error || self->closing_) {
                    self->Close();
                    return;
                }
                self->HandleFrame(header);
            }));
    }

    void HandleFrame(protocol::Header header) {
        const auto body = std::span(body_).first(header.size);
        switch (message_rate_.Receive(MessageRate::Clock::now())) {
            case MessageRate::Decision::Accept:
                HandleRequest(header, body);
                break;
            case MessageRate::Decision::Reject: {
                const auto payload = protocol::DecodeCommand(header, body);
                Reply(Status::RateLimited, payload ? ClientOrderId(*payload) : 0);
                break;
            }
            case MessageRate::Decision::Close:
                Close();
                break;
        }
        ReadHeader();
    }

    void HandleRequest(protocol::Header header, std::span<const std::uint8_t> body) {
        if (header.type == protocol::Type::Login) {
            Login(body);
            return;
        }
        if (!actor_) {
            Reply(Status::NotAuthenticated);
            return;
        }
        const auto payload = protocol::DecodeCommand(header, body);
        if (!payload) {
            Reply(Status::InvalidMessage);
            return;
        }
        if (!IsAuthorized(actor_->role, *payload)) {
            gateway_.security_log_.Forbidden(*actor_, header.type);
            Reply(Status::Forbidden, ClientOrderId(*payload));
            return;
        }
        const auto* kill = std::get_if<KillSwitch>(&*payload);
        const auto* unblock = std::get_if<Unblock>(&*payload);
        if ((kill && !gateway_.accounts_.IsTrader(kill->participant_id)) ||
            (unblock && !gateway_.accounts_.IsTrader(unblock->participant_id))) {
            Reply(Status::InvalidMessage);
            return;
        }
        const bool snapshot = header.type == protocol::Type::SubscribeBook ||
                              header.type == protocol::Type::GetBookSnapshot;
        if ((snapshot && snapshot_pending_) ||
            !gateway_.pipeline_.Submit(Command{*actor_, *payload, session_id_})) {
            Reply(Status::Busy, ClientOrderId(*payload));
            return;
        }
        snapshot_pending_ |= snapshot;
    }

    void Login(std::span<const std::uint8_t> body) {
        if (actor_) {
            Reply(Status::InvalidMessage);
            return;
        }
        const auto login = protocol::DecodeLogin(body);
        const auto actor = login ? gateway_.accounts_.Authenticate(*login) : std::nullopt;
        if (!actor || !gateway_.Claim(*actor, shared_from_this())) {
            close_after_write_ = true;
            Reply(Status::LoginFailed);
            return;
        }
        actor_ = actor;
        login_timer_.cancel();
        Reply(Status::LoggedIn);
    }

    void Reply(Status status, std::uint64_t order_id = 0) {
        auto frame = protocol::EncodeReply(0, 0, status, order_id);
        if (ReserveReply(frame.size)) {
            EnqueueReserved({frame, frame.size, false});
        }
    }

    bool ReserveReply(std::size_t bytes) {
        if (closing_) {
            return false;
        }
        // Count posted frames as well as the actual write queue.
        if (reply_budget_.TryReserve(bytes)) {
            return true;
        }
        if (!closing_.exchange(true)) {
            asio::post(strand_, [self = shared_from_this()] {
                self->gateway_.security_log_.SlowClient(self->actor_);
                self->Close();
            });
        }
        return false;
    }

    struct QueuedReply {
        protocol::OutboundMessage frame;
        std::size_t size;
        bool completes_snapshot;
    };

    void EnqueueReserved(QueuedReply reply) {
        if (closing_) {
            reply_budget_.Release(reply.size);
            return;
        }
        replies_.push_back(std::move(reply));
        if (replies_.size() == 1) {
            WriteReply();
        }
    }

    void WriteReply() {
        const auto& message = replies_.front().frame;
        const auto* frame = std::get_if<protocol::ReplyFrame>(&message);
        const auto buffer = frame ? asio::buffer(frame->bytes.data(), frame->size)
                                  : asio::buffer(std::get<std::vector<std::uint8_t>>(message));
        asio::async_write(socket_, buffer, asio::bind_executor(strand_,
            [self = shared_from_this()](asio::error_code error, std::size_t) {
                const auto size = self->replies_.front().size;
                const bool completes_snapshot = self->replies_.front().completes_snapshot;
                self->replies_.pop_front();
                self->reply_budget_.Release(size);
                if (completes_snapshot) self->snapshot_pending_ = false;
                if (error || self->closing_) {
                    self->Close();
                    for (const auto& reply : self->replies_) self->reply_budget_.Release(reply.size);
                    self->replies_.clear();
                } else if (!self->replies_.empty()) {
                    self->WriteReply();
                } else if (self->close_after_write_) {
                    self->Close();
                }
            }));
    }

    void Close() {
        if (closed_) {
            return;
        }
        closed_ = true;
        closing_ = true;
        login_timer_.cancel();
        asio::error_code ignored;
        socket_.close(ignored);
        gateway_.Release(this, actor_);
    }

    inline static std::atomic<std::uint64_t> next_session_id_{0};
    const std::uint64_t session_id_ = ++next_session_id_;

    Gateway& gateway_;
    tcp::socket socket_;
    asio::strand<asio::io_context::executor_type> strand_;
    asio::steady_timer login_timer_;
    std::optional<Actor> actor_;
    protocol::HeaderBytes header_{};
    std::array<std::uint8_t, protocol::login_size> body_{};
    std::deque<QueuedReply> replies_;
    ReplyBudget reply_budget_;
    std::atomic<bool> closing_{false};
    bool closed_ = false;
    bool close_after_write_ = false;
    bool snapshot_pending_ = false;
    MessageRate message_rate_{MessageRate::Clock::now()};
};

Gateway::Gateway(asio::io_context& io, std::uint16_t port, const Accounts& accounts,
                 Pipeline& pipeline, SecurityLog& security_log)
    : io_(io), accounts_(accounts), pipeline_(pipeline), security_log_(security_log),
      max_pending_reply_bytes_(ReadTcpWriteBudget()),
      acceptor_(io, tcp::endpoint(asio::ip::address_v4::loopback(), port)),
      dispatcher_(asio::make_strand(io)) {}

std::uint16_t Gateway::Port() const {
    return acceptor_.local_endpoint().port();
}

void Gateway::Start() {
    asio::dispatch(dispatcher_, [this] { Accept(); });
}

void Gateway::Accept() {
    acceptor_.async_accept(asio::bind_executor(dispatcher_, [this](asio::error_code error, tcp::socket socket) {
        if (error == asio::error::operation_aborted) {
            return;
        }
        if (error == asio::error::connection_aborted) {
            Accept();
            return;
        }
        if (error) {
            throw asio::system_error(error, "accept");
        }
        auto session = std::make_shared<Session>(*this, std::move(socket));
        std::shared_ptr<Session> evicted;
        {
            std::scoped_lock lock(sessions_mutex_);
            if (pending_logins_.size() == max_pending_logins) {
                evicted = std::move(pending_logins_.front());
                pending_logins_.pop_front();
            }
            pending_logins_.push_back(session);
        }
        session->Start();
        if (evicted) {
            // Wait for the old socket to close before accepting another replacement.
            evicted->EvictPendingLogin();
        } else {
            Accept();
        }
    }));
}

bool Gateway::Claim(Actor actor, const std::shared_ptr<Session>& session) {
    std::scoped_lock lock(sessions_mutex_);
    const auto pending = std::ranges::find(pending_logins_, session);
    const bool uses_non_admin_slot = actor.role != Role::Admin;
    if (pending == pending_logins_.end() ||
        (uses_non_admin_slot && non_admin_sessions_ >= max_non_admin_sessions) ||
        !sessions_.try_emplace(actor.id, session).second) {
        return false;
    }
    if (uses_non_admin_slot) {
        ++non_admin_sessions_;
    }
    pending_logins_.erase(pending);
    return true;
}

void Gateway::Release(const Session* session, const std::optional<Actor>& actor) {
    std::scoped_lock lock(sessions_mutex_);
    if (actor) {
        if (sessions_.erase(actor->id) && actor->role != Role::Admin) {
            --non_admin_sessions_;
        }
    } else {
        std::erase_if(pending_logins_, [session](const auto& pending) {
            return pending.get() == session;
        });
    }
}

std::shared_ptr<Gateway::Session> Gateway::Find(std::uint64_t participant) {
    std::scoped_lock lock(sessions_mutex_);
    const auto session = sessions_.find(participant);
    return session == sessions_.end() ? nullptr : session->second.lock();
}

void Gateway::NotifyResults() {
    if (!dispatch_scheduled_.exchange(true)) {
        asio::post(dispatcher_, [this] { DispatchResults(); });
    }
}

void Gateway::DispatchResults() {
    for (std::size_t count = 0; count < 32; ++count) {
        const auto result = pipeline_.NextResult();
        if (!result) {
            break;
        }
        const auto reports = std::span(result->reports);
        // A command consumes one write slot per recipient, including interleaved
        // maker/taker executions and cancellations belonging to different owners.
        std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> batches;
        std::unordered_map<std::uint64_t, std::shared_ptr<Session>> targets;
        std::shared_ptr<Session> snapshot_target;
        std::vector<std::uint8_t> public_batch;
        for (std::size_t index = 0; index < reports.size(); ++index) {
            const auto& report = reports[index];
            if (report.public_event) {
                const auto bytes = protocol::EncodeBookEvent(*report.public_event);
                public_batch.insert(public_batch.end(), bytes.begin(), bytes.end());
            }
            const auto* snapshot = std::get_if<BookSnapshot>(&report.event);
            const auto session = Find(report.recipient);
            if (!session) continue;
            if (snapshot || std::holds_alternative<SubscriptionStopped>(report.event)) {
                // A delayed response must not subscribe a new login of the same actor.
                if (session->Id() != result->session_id || session->Closing()) continue;
                if (snapshot) {
                    snapshot_target = session;
                    if (snapshot->subscribe) subscribers_[report.recipient] = session;
                } else {
                    subscribers_.erase(report.recipient);
                }
            }
            targets[report.recipient] = session;
            auto message = protocol::EncodeReport(result->sequence, index, report);
            auto& batch = batches[report.recipient];
            if (const auto* frame = std::get_if<protocol::ReplyFrame>(&message)) {
                batch.insert(batch.end(), frame->bytes.begin(), frame->bytes.begin() + frame->size);
            } else {
                auto& bytes = std::get<std::vector<std::uint8_t>>(message);
                if (batch.empty()) batch = std::move(bytes);
                else batch.insert(batch.end(), bytes.begin(), bytes.end());
            }
        }
        for (auto it = subscribers_.begin(); it != subscribers_.end();) {
            const auto session = it->second.lock();
            if (!session || session->Closing()) {
                it = subscribers_.erase(it);
                continue;
            }
            if (!public_batch.empty()) {
                if (targets.contains(it->first) && targets.at(it->first) != session) {
                    it = subscribers_.erase(it);
                    continue;
                }
                targets[it->first] = session;
                auto& batch = batches[it->first];
                batch.insert(batch.end(), public_batch.begin(), public_batch.end());
            }
            ++it;
        }
        for (auto& [recipient, batch] : batches) {
            const auto& session = targets.at(recipient);
            session->Deliver(std::move(batch), session == snapshot_target);
        }
    }
    dispatch_scheduled_ = false;
    if (pipeline_.HasResults()) {
        NotifyResults();
    }
}

}  // namespace ome
