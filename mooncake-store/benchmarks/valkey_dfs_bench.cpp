// Load generator for the valkey-large-object DFS backend through the Mooncake
// Client: GET threads Query + Get prefilled keys, SET threads Put fresh keys,
// all as DFS-only objects, so every byte moves between this process and
// Valkey over the module's RDMA commands.

#include <gflags/gflags.h>
#include <glog/logging.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "client_service.h"
#include "storage/distributed/distributed_storage_backend.h"
#include "storage/distributed/valkey/valkey_object_storage_adapter.h"

DEFINE_string(master, "127.0.0.1:50051", "Mooncake master address");
DEFINE_string(local_hostname, "127.0.0.1:18301", "This client's hostname");
DEFINE_string(prefix, "bench", "Key prefix; use one per run");
DEFINE_uint64(value_size, 4 << 20, "Object size in bytes");
DEFINE_uint64(keys, 256, "Keys to prefill and read");
DEFINE_uint32(get_threads, 8, "Threads issuing Query + Get");
DEFINE_uint32(set_threads, 8, "Threads issuing Put of fresh keys");
DEFINE_uint32(duration, 60, "Seconds of mixed load after the fill");
DEFINE_uint32(interval, 10, "Seconds between progress lines");
DEFINE_bool(fill, true, "Prefill the read keys before the mixed phase");

namespace mooncake {
namespace {

using Clock = std::chrono::steady_clock;

struct Stats {
    std::mutex mutex;
    std::vector<uint32_t> latency_us;
    uint64_t ops = 0, errors = 0;
    void Add(bool ok, Clock::duration latency) {
        std::lock_guard lock(mutex);
        if (!ok) {
            ++errors;
            return;
        }
        ++ops;
        latency_us.push_back(static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(latency)
                .count()));
    }
    // Returns and clears this interval's counts.
    std::string Drain(const char* name, double seconds, bool bandwidth = true) {
        std::lock_guard lock(mutex);
        std::sort(latency_us.begin(), latency_us.end());
        auto pct = [&](double p) {
            return latency_us.empty()
                       ? 0.0
                       : latency_us[std::min(
                             latency_us.size() - 1,
                             static_cast<size_t>(p * latency_us.size()))] /
                             1000.0;
        };
        char gbps[32] = "";
        if (bandwidth)
            std::snprintf(gbps, sizeof(gbps), " %.1f Gbps",
                          ops * FLAGS_value_size * 8 / seconds / 1e9);
        char line[256];
        std::snprintf(line, sizeof(line),
                      "%s%s %.0f ops/s p50 %.2f ms p99 %.2f ms p99.9 %.2f ms "
                      "errors %lu",
                      name, gbps, ops / seconds, pct(0.50), pct(0.99),
                      pct(0.999), errors);
        latency_us.clear();
        ops = errors = 0;
        return line;
    }
};

ReplicateConfig DfsOnly() {
    ReplicateConfig config;
    config.replica_num = 0;
    config.dfs_replica_num = 1;
    return config;
}

std::string ReadKey(uint64_t i) {
    return FLAGS_prefix + ":r:" + std::to_string(i);
}

int Run() {
    auto created = Client::Create(FLAGS_local_hostname, "P2PHANDSHAKE", "tcp",
                                  std::nullopt, FLAGS_master);
    if (!created) {
        LOG(ERROR) << "Client::Create failed";
        return 1;
    }
    std::shared_ptr<Client> client = *created;
    FileStorageConfig file_config;
    file_config.storage_backend_type = StorageBackendType::kDistributed;
    auto backend = std::make_shared<DistributedStorageBackend>(
        file_config, DistributedStorageConfig::FromEnvironment(), nullptr,
        std::make_unique<ValkeyObjectStorageAdapter>());
    if (!backend->Init()) {
        LOG(ERROR) << "Valkey DFS backend init failed";
        return 1;
    }
    client->SetDfsStorageBackend(backend);

    const size_t size = FLAGS_value_size;
    if (FLAGS_fill) {
        // Fill with every thread so it runs at the backend's concurrency.
        const uint32_t threads = FLAGS_get_threads + FLAGS_set_threads;
        std::atomic<uint64_t> next{0}, failed{0};
        const auto start = Clock::now();
        std::vector<std::thread> workers;
        for (uint32_t t = 0; t < threads; ++t)
            workers.emplace_back([&] {
                std::vector<char> value(size, 'f');
                std::vector<Slice> slices{{value.data(), size}};
                for (uint64_t i; (i = next++) < FLAGS_keys;)
                    if (!client->Put(ReadKey(i), slices, DfsOnly())) ++failed;
            });
        for (auto& worker : workers) worker.join();
        const double seconds =
            std::chrono::duration<double>(Clock::now() - start).count();
        std::printf("fill %lu keys x %lu B in %.1f s: %.1f Gbps, failed %lu\n",
                    FLAGS_keys, size, seconds,
                    FLAGS_keys * size * 8 / seconds / 1e9, failed.load());
        std::fflush(stdout);
    }

    Stats gets, sets, queries;
    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    for (uint32_t t = 0; t < FLAGS_get_threads; ++t)
        workers.emplace_back([&, t] {
            std::mt19937_64 random(t + 1);
            std::vector<char> out(size);
            std::vector<Slice> slices{{out.data(), size}};
            while (!stop) {
                const auto key = ReadKey(random() % FLAGS_keys);
                const auto start = Clock::now();
                auto query = client->Query(key);
                // The master RPC's share of the GET, reported on its own.
                queries.Add(query.has_value(), Clock::now() - start);
                const bool ok = query && client->Get(key, *query, slices);
                gets.Add(ok, Clock::now() - start);
            }
        });
    for (uint32_t t = 0; t < FLAGS_set_threads; ++t)
        workers.emplace_back([&, t] {
            std::vector<char> value(size, 's');
            std::vector<Slice> slices{{value.data(), size}};
            for (uint64_t seq = 0; !stop; ++seq) {
                const auto key = FLAGS_prefix + ":w:" + std::to_string(t) +
                                 ":" + std::to_string(seq);
                const auto start = Clock::now();
                const bool ok = client->Put(key, slices, DfsOnly()).has_value();
                sets.Add(ok, Clock::now() - start);
            }
        });

    const auto end = Clock::now() + std::chrono::seconds(FLAGS_duration);
    auto last = Clock::now();
    while (Clock::now() < end) {
        std::this_thread::sleep_for(std::chrono::seconds(FLAGS_interval));
        const auto now = Clock::now();
        const double seconds =
            std::chrono::duration<double>(now - last).count();
        last = now;
        std::printf(
            "[%4.0fs] %s | %s | QUERY-in-GET %s\n",
            FLAGS_duration - std::chrono::duration<double>(end - now).count(),
            gets.Drain("GET", seconds).c_str(),
            sets.Drain("SET", seconds).c_str(),
            queries.Drain("", seconds, /*bandwidth=*/false).c_str());
        std::fflush(stdout);
    }
    stop = true;
    for (auto& worker : workers) worker.join();
    return 0;
}

}  // namespace
}  // namespace mooncake

int main(int argc, char** argv) {
    gflags::ParseCommandLineFlags(&argc, &argv, true);
    google::InitGoogleLogging(argv[0]);
    return mooncake::Run();
}
