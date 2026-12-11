#include "gateway.hpp"
#include "ome/mock_engine.hpp"

#include <atomic>
#include <charconv>
#include <csignal>
#include <exception>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {

unsigned ParseNumber(std::string_view value, unsigned min, unsigned max, const char* name) {
    unsigned number{};
    const auto end = value.data() + value.size();
    const auto [ptr, error] = std::from_chars(value.data(), end, number);
    if (error != std::errc{} || ptr != end || number < min || number > max) {
        throw std::invalid_argument(name);
    }
    return number;
}

int Serve(std::uint16_t port, const char* journal, const char* accounts_path, unsigned network_threads) {
    const ome::Accounts accounts(accounts_path);
    ome::MockEngine engine;
    ome::Pipeline pipeline(engine, journal);
    ome::SecurityLog security_log;
    asio::io_context io;
    ome::Gateway gateway(io, port, accounts, pipeline, security_log);
    asio::signal_set signals(io, SIGINT, SIGTERM);

    const auto stop = [&] {
        pipeline.Stop();
        io.stop();
    };
    signals.async_wait([&](asio::error_code error, int) {
        if (!error) {
            stop();
        }
    });

    std::mutex failure_mutex;
    std::exception_ptr failure;
    std::atomic<unsigned> active_network_workers{network_threads};
    const auto guarded = [&](auto work) {
        try {
            work();
        } catch (...) {
            {
                std::scoped_lock lock(failure_mutex);
                if (!failure) {
                    failure = std::current_exception();
                }
            }
            stop();
        }
    };

    std::vector<std::jthread> workers;
    workers.reserve(network_threads + 2);
    gateway.Start();
    std::cout << "Stakan (mock engine) listening on 127.0.0.1:" << gateway.Port() << std::endl;
    try {
        workers.emplace_back([&] { guarded([&] { pipeline.RunSequencer(); }); });
        workers.emplace_back([&] {
            guarded([&] { pipeline.RunEngine([&] { gateway.NotifyResults(); }); });
        });
        for (unsigned i = 0; i < network_threads; ++i) {
            workers.emplace_back([&] {
                guarded([&] { io.run(); });
                if (active_network_workers.fetch_sub(1) == 1) {
                    security_log.Close();
                }
            });
        }
    } catch (...) {
        stop();
        security_log.Close();
        throw;
    }
    // Keep diagnostic I/O on the calling thread, outside the four workers.
    guarded([&] { security_log.Run(std::clog); });
    for (auto& worker : workers) {
        worker.join();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4 && argc != 5) {
        std::cerr << "Usage: ome_server <port> <wal-file> <accounts-file> [network-threads]\n";
        return 2;
    }
    try {
        const auto port = static_cast<std::uint16_t>(ParseNumber(argv[1], 0, 65535, "invalid port"));
        const auto workers = argc == 5 ? ParseNumber(argv[4], 1, 16, "invalid worker count") : 2;
        return Serve(port, argv[2], argv[3], workers);
    } catch (const std::exception& error) {
        std::cerr << "Stakan: " << error.what() << '\n';
        return 1;
    }
}
