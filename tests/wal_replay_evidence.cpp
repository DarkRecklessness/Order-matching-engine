#include "ome/matching_engine.hpp"
#include "ome/protocol.hpp"
#include "ome/wal.hpp"

#include <exception>
#include <iostream>

namespace {

void PrintFrame(char kind, std::uint64_t recipient, std::span<const std::uint8_t> bytes) {
    constexpr char hex[] = "0123456789abcdef";
    std::cout << kind << ' ' << recipient << ' ';
    for (const auto byte : bytes) {
        std::cout << hex[byte >> 4] << hex[byte & 15];
    }
    std::cout << '\n';
}

void PrintReport(char kind, std::uint64_t sequence, std::uint32_t index, const ome::Report& report) {
    const auto encoded = ome::protocol::EncodeReport(sequence, index, report);
    if (const auto* frame = std::get_if<ome::protocol::ReplyFrame>(&encoded)) {
        PrintFrame(kind, report.recipient, std::span(frame->bytes).first(frame->size));
    } else {
        PrintFrame(kind, report.recipient, std::get<std::vector<std::uint8_t>>(encoded));
    }
}

class RecordingEngine final : public ome::Engine {
public:
    std::vector<ome::Report> Apply(const ome::SequencedCommand& command) override {
        const auto& actor = command.command.actor;
        std::cout << "A " << command.sequence << ' ' << command.unix_time_ns << ' '
                  << actor.id << ' ' << static_cast<unsigned>(actor.role) << '\n';
        auto reports = engine_.Apply(command);
        for (std::size_t index = 0; index < reports.size(); ++index) {
            const auto& report = reports[index];
            PrintReport('R', command.sequence, index, report);
            if (report.public_event) {
                PrintFrame('E', 0, ome::protocol::EncodeBookEvent(*report.public_event));
            }
        }
        return reports;
    }

    void PrintSnapshot(std::uint64_t sequence) {
        const auto reports = engine_.Apply(
            {sequence, 0, {{1, ome::Role::Observer}, ome::GetBookSnapshot{}}});
        PrintReport('S', sequence, 0, reports.at(0));
    }

private:
    ome::MatchingEngine engine_;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: ome_wal_replay_evidence <test WAL>\n";
        return 2;
    }
    try {
        RecordingEngine engine;
        const ome::TradingRules rules;
        ome::Wal wal(argv[1], rules.ReplayKey());
        const auto sequence = wal.Replay(engine);
        std::cout << "L " << sequence << '\n';
        engine.PrintSnapshot(sequence);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
