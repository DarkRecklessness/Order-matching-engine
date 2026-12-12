#pragma once

#include "ome/bounded_queue.hpp"
#include "ome/wal.hpp"

#include <atomic>
#include <functional>

namespace ome {

class Pipeline {
public:
    Pipeline(Engine& engine, const std::filesystem::path& journal, std::string_view replay_key = {});

    bool Submit(Command command);
    bool HasResults() const;
    std::optional<CommandResult> NextResult();
    void RunSequencer();
    void RunEngine(const std::function<void()>& notify_results);
    void Stop();

private:
    using Batch = std::vector<SequencedCommand>;

    SequencedCommand Sequence(Command command);

    Engine& engine_;
    Wal wal_;
    std::uint64_t last_sequence_;
    std::atomic<bool> stopped_{false};
    BoundedQueue<Command> incoming_{256};
    BoundedQueue<Batch> durable_{8};
    BoundedQueue<CommandResult> outgoing_{256};
};

}  // namespace ome
