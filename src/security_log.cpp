#include "ome/security_log.hpp"

#include <stdexcept>

namespace ome {

void SecurityLog::Forbidden(Actor actor, protocol::Type command) {
    Record({std::chrono::system_clock::now(), actor, command, Reason::Forbidden});
}

void SecurityLog::SlowClient(std::optional<Actor> actor) {
    Record({std::chrono::system_clock::now(), actor, std::nullopt, Reason::SlowClient});
}

void SecurityLog::Record(Event event) {
    if (!events_.TryPush(event)) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
    }
}

void SecurityLog::Close() {
    events_.Close();
}

void SecurityLog::Run(std::ostream& output) {
    const auto report_dropped = [&] {
        if (const auto count = dropped_.exchange(0, std::memory_order_relaxed); count != 0) {
            output << "security dropped_events=" << count << '\n';
        }
    };

    while (const auto event = events_.Pop()) {
        report_dropped();
        const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            event->time.time_since_epoch()).count();
        output << "security unix_time_ms=" << timestamp;
        if (event->actor) {
            const char* role = "trader";
            if (event->actor->role == Role::Admin) role = "admin";
            if (event->actor->role == Role::Observer) role = "observer";
            output << " participant=" << event->actor->id
                   << " role=" << role;
        }
        if (event->command) {
            output << " command=" << static_cast<unsigned>(*event->command);
        }
        output << " reason=" << (event->reason == Reason::Forbidden ? "forbidden" : "slow_client")
               << '\n' << std::flush;
        if (!output) {
            throw std::runtime_error("cannot write security log");
        }
    }
    report_dropped();
    output.flush();
    if (!output) {
        throw std::runtime_error("cannot write security log");
    }
}

}  // namespace ome
