#pragma once

#include "ome/bounded_queue.hpp"
#include "ome/protocol.hpp"

#include <atomic>
#include <chrono>
#include <ostream>

namespace ome {

class SecurityLog {
public:
    void Forbidden(Actor actor, protocol::Type command);
    void SlowClient(std::optional<Actor> actor);
    void Close();
    void Run(std::ostream& output);

private:
    enum class Reason { Forbidden, SlowClient };

    struct Event {
        std::chrono::system_clock::time_point time;
        std::optional<Actor> actor;
        std::optional<protocol::Type> command;
        Reason reason;
    };

    void Record(Event event);

    BoundedQueue<Event> events_{256};
    std::atomic<std::size_t> dropped_{0};
};

}  // namespace ome
