#include "ome/pipeline.hpp"

#include <chrono>
#include <limits>
#include <stdexcept>

namespace ome {

Pipeline::Pipeline(Engine& engine, const std::filesystem::path& journal, std::string_view replay_key)
    : engine_(engine), wal_(journal, replay_key), last_sequence_(wal_.Replay(engine_)) {}

bool Pipeline::Submit(Command command) {
    return incoming_.TryPush(std::move(command));
}

bool Pipeline::HasResults() const {
    return !outgoing_.Empty();
}

std::optional<CommandResult> Pipeline::NextResult() {
    return outgoing_.TryPop();
}

SequencedCommand Pipeline::Sequence(Command command) {
    if (last_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
        throw std::runtime_error("WAL sequence exhausted");
    }
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    return {++last_sequence_, static_cast<std::uint64_t>(ns), std::move(command)};
}

void Pipeline::RunSequencer() {
    while (auto first = incoming_.Pop()) {
        if (stopped_) {
            return;
        }
        Batch batch;
        batch.reserve(Wal::max_batch);
        batch.push_back(Sequence(std::move(*first)));
        while (batch.size() < Wal::max_batch) {
            auto next = incoming_.TryPop();
            if (!next) {
                break;
            }
            batch.push_back(Sequence(std::move(*next)));
        }
        wal_.Append(batch);
        if (!durable_.Push(std::move(batch))) {
            return;
        }
    }
}

void Pipeline::RunEngine(const std::function<void()>& notify_results) {
    while (auto batch = durable_.Pop()) {
        for (const auto& command : *batch) {
            if (stopped_) {
                return;
            }
            CommandResult result{command.sequence, engine_.Apply(command), command.command.session_id};
            if (!outgoing_.Push(std::move(result))) {
                return;
            }
            notify_results();
        }
    }
}

void Pipeline::Stop() {
    stopped_ = true;
    incoming_.Close();
    durable_.Close();
    outgoing_.Close();
}

}  // namespace ome
