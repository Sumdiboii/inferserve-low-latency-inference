#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

namespace inferserve::load_generator {

struct LoadAverages {
    double one_minute;
    double five_minutes;
    double fifteen_minutes;
};

struct BenchmarkMetadata {
    std::string run_timestamp_utc;
    std::string traffic_pattern;
    std::string mode;
    std::string transport;
    std::size_t request_count = 0;
    std::size_t warmup_count = 0;
    std::size_t input_size = 2;
    double duration_seconds = 0.0;
    std::optional<double> configured_rate_per_second;
    std::optional<double> scheduled_duration_seconds;
    std::optional<std::uint64_t> poisson_seed;
    std::optional<std::size_t> concurrency;
    std::optional<std::size_t> effective_worker_count;
    std::optional<std::size_t> completion_worker_count;
    std::optional<std::size_t> pending_request_queue_capacity;
    std::optional<std::size_t> pending_completion_queue_capacity;
    std::optional<std::size_t> max_outstanding_admitted_inferences;
    std::optional<std::size_t> max_concurrent_http_exchanges;
    std::optional<std::size_t> max_outstanding_generator_requests;
    std::optional<double> client_user_cpu_seconds;
    std::optional<double> client_system_cpu_seconds;
    std::optional<double> client_cpu_percent_of_one_core;
    std::optional<std::uint64_t> completion_polling_interval_ms;
    std::string http_host;
    std::optional<std::uint16_t> http_port;
    std::optional<std::string> cpu_architecture;
    std::optional<std::string> cpu_model;
    std::optional<std::size_t> logical_cpu_count;
    std::optional<std::vector<std::size_t>> process_cpu_affinity;
    std::optional<std::string> kernel_version;
    std::optional<LoadAverages> system_load_start;
    std::optional<LoadAverages> system_load_end;
    std::optional<std::uint64_t> cgroup_cpu_quota_us;
    std::optional<std::uint64_t> cgroup_cpu_period_us;
    std::optional<double> cgroup_cpu_limit;
};

void write_benchmark_metadata_json(std::ostream& output, const BenchmarkMetadata& metadata);
void export_benchmark_metadata_json(const std::string& csv_path, const BenchmarkMetadata& metadata);
void collect_benchmark_environment_start(BenchmarkMetadata& metadata);
void collect_benchmark_environment_end(BenchmarkMetadata& metadata);

}  // namespace inferserve::load_generator
