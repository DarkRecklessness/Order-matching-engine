#pragma once

#include <filesystem>
#include <list>
#include <map>
#include <memory_resource>
#include <string>
#include <unordered_map>

#include "ome/command.hpp"

namespace ome {

struct TradingRules {
    std::uint64_t min_price = 1;
    std::uint64_t max_price = 1'000'000'000;
    std::uint64_t max_quantity = 1'000'000;
    std::uint64_t max_open = 256;

    static TradingRules Load(const std::filesystem::path& path);
    std::string ReplayKey() const;
};

class MatchingEngine final : public Engine {
public:
    explicit MatchingEngine(TradingRules rules = {});
    std::vector<Report> Apply(const SequencedCommand& command) override;

private:
    struct Order {
        std::uint64_t owner;
        std::uint64_t client_id;
        ReportedOrder state;
    };
    using Queue = std::pmr::list<Order>;
    struct Level {
        explicit Level(std::pmr::memory_resource* pool) : orders(pool) {}
        Queue orders;
        std::uint64_t quantity = 0;
    };
    using Book = std::pmr::map<std::uint64_t, Level>;
    struct Location {
        Book::iterator level;
        Queue::iterator order;
    };
    struct Trader {
        explicit Trader(std::pmr::memory_resource* pool) : active(pool) {}
        bool blocked = false;
        std::uint64_t last_id = 0;
        std::pmr::unordered_map<std::uint64_t, Location> active;
    };

    std::vector<Report> Place(std::uint64_t owner, const NewOrder& request);
    std::vector<Report> Cancel(std::uint64_t owner, std::uint64_t id);
    Report RemoveOrder(Location location, CancelReason reason);
    std::vector<Report> BlockTrader(std::uint64_t admin, std::uint64_t participant);
    BookSnapshot Snapshot() const;
    OwnOrders GetOwnOrders(std::uint64_t owner) const;
    static Report Cancellation(Order& order, CancelReason reason);
    BookEvent PublicEvent(BookEventKind kind, const ReportedOrder& order,
                          std::uint64_t execution_quantity = 0) const;
    void Clear(Book& book, std::vector<Report>& reports);

    TradingRules rules_;
    std::pmr::unsynchronized_pool_resource pool_;
    Book bids_{&pool_}, asks_{&pool_};
    std::unordered_map<std::uint64_t, Trader> traders_;
    std::uint64_t last_exchange_id_ = 0;
    std::uint64_t last_book_event_ = 0;
    bool open_ = false;
};

}  // namespace ome
