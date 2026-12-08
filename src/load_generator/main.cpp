#include "closed_loop_executor.hpp"
#include "open_loop_executor.hpp"
#include "benchmark_metadata.hpp"
#include "csv_export.hpp"
#include "dispatch_lag.hpp"
#include "http_transport.hpp"
#include "performance_stats.hpp"
#include "traffic_pattern.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#endif

namespace {

template <typename Integer>
bool parse_integer(std::string_view text, Integer& value)
{
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size();
}

bool parse_rate(std::string_view text, double& value)
{
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size();
}

struct Options {
    std::string_view csv_output_path;
    std::string_view http_host;
    std::uint16_t http_port = 0;
    std::size_t warmup_count = 0;
    std::size_t input_size = 2;
    std::size_t open_loop_concurrency = inferserve::load_generator::kOpenLoopWorkerCount;
    std::chrono::milliseconds polling_interval =
        inferserve::load_generator::kHttpCompletionPollingInterval;
};

bool parse_options(int argc, char* argv[], int positional_argc, Options& options, bool allow_concurrency)
{
    int argument = positional_argc;
    while (argument < argc) {
        const std::string_view option(argv[argument++]);
        if (option == "--csv" && argument < argc && options.csv_output_path.empty()) {
            options.csv_output_path = argv[argument++];
            if (options.csv_output_path.empty()) {
                return false;
            }
        } else if (option == "--warmup-count" && argument < argc) {
            if (!parse_integer(std::string_view(argv[argument++]), options.warmup_count)) {
                return false;
            }
        } else if (option == "--concurrency" && allow_concurrency && argument < argc) {
            std::size_t concurrency = 0;
            if (!parse_integer(std::string_view(argv[argument++]), concurrency) ||
                concurrency == 0 ||
                concurrency > inferserve::load_generator::kMaxOpenLoopConcurrency) {
                return false;
            }
            options.open_loop_concurrency = concurrency;
        } else if (option == "--poll-interval-ms" && argument < argc) {
            std::uint64_t interval_ms = 0;
            if (!parse_integer(std::string_view(argv[argument++]), interval_ms) ||
                interval_ms == 0 || interval_ms > 60000) {
                return false;
            }
            options.polling_interval = std::chrono::milliseconds(interval_ms);
        } else if (option == "--input-size" && argument < argc) {
            if (!parse_integer(std::string_view(argv[argument++]), options.input_size) ||
                options.input_size == 0 || options.input_size > 4096) {
                return false;
            }
        } else if (option == "--http" && argument + 1 < argc && options.http_host.empty()) {
            options.http_host = argv[argument++];
            unsigned int port = 0;
            if (options.http_host.empty() || !parse_integer(std::string_view(argv[argument++]), port) ||
                port == 0 || port > 65535) {
                return false;
            }
            options.http_port = static_cast<std::uint16_t>(port);
        } else {
            return false;
        }
    }
    return true;
}

void print_usage()
{
    std::cerr << "Usage:\n"
                 "  inferserve_load_generator fixed-rate <count> <rate-per-second> [--concurrency <N>] [--warmup-count <N>] [--poll-interval-ms <N>] [--input-size <N>] [--http <host> <port>] [--csv <file>]\n"
                 "  inferserve_load_generator burst <count> [--concurrency <N>] [--warmup-count <N>] [--poll-interval-ms <N>] [--input-size <N>] [--http <host> <port>] [--csv <file>]\n"
                 "  inferserve_load_generator poisson <count> <rate-per-second> <seed> [--concurrency <N>] [--warmup-count <N>] [--poll-interval-ms <N>] [--input-size <N>] [--http <host> <port>] [--csv <file>]\n"
                 "  inferserve_load_generator closed-loop <count> [--warmup-count <N>] [--poll-interval-ms <N>] [--input-size <N>] [--http <host> <port>] [--csv <file>]\n";
}

std::string utc_timestamp()
{
    const std::time_t timestamp = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc_time{};
#if defined(_WIN32)
    gmtime_s(&utc_time, &timestamp);
#else
    gmtime_r(&timestamp, &utc_time);
#endif
    std::ostringstream output;
    output << std::put_time(&utc_time, "%Y-%m-%dT%H:%M:%SZ");
    return output.str();
}

void print_rate(std::string_view label, const std::optional<double>& rate)
{
    std::cout << label << ": ";
    if (rate.has_value()) {
        std::cout << *rate << " requests/s\n";
    } else {
        std::cout << "n/a\n";
    }
}

std::optional<std::pair<double, double>> process_cpu_seconds()
{
#if !defined(_WIN32)
    rusage usage{};
    if (::getrusage(RUSAGE_SELF, &usage) == 0) {
        const auto seconds = [](const timeval& value) {
            return static_cast<double>(value.tv_sec) + static_cast<double>(value.tv_usec) / 1'000'000.0;
        };
        return std::pair{seconds(usage.ru_utime), seconds(usage.ru_stime)};
    }
#endif
    return std::nullopt;
}

void print_latency_summary(std::string_view label,
                           const std::optional<inferserve::load_generator::LatencyPercentiles>& values)
{
    std::cout << label << " (ms): ";
    if (values.has_value()) {
        std::cout << "p50=" << values->p50_ms << " p95=" << values->p95_ms
                  << " p99=" << values->p99_ms << " samples=" << values->sample_count << '\n';
    } else {
        std::cout << "n/a\n";
    }
}

}  // namespace

int main(int argc, char* argv[])
{
    if (argc < 3) {
        print_usage();
        return 1;
    }

    std::size_t count = 0;
    if (!parse_integer(std::string_view(argv[2]), count)) {
        std::cerr << "count must be a non-negative integer\n";
        return 1;
    }

    try {
        std::vector<double> arrivals;
        const std::string_view pattern(argv[1]);
        Options options;
        std::optional<double> configured_rate;
        std::optional<std::uint64_t> poisson_seed;
        std::optional<std::size_t> concurrency;
        const bool closed_loop = pattern == "closed-loop";
        std::cout << std::fixed << std::setprecision(3);
        std::mutex output_mutex;
        const auto execute_request = [&options, &output_mutex, pattern = std::string(pattern)](
                                         std::size_t index, double scheduled_seconds) {
            if (!options.http_host.empty()) {
                return inferserve::load_generator::send_infer_request(
                    options.http_host, options.http_port, options.polling_interval, options.input_size);
            }
            const std::lock_guard lock(output_mutex);
            std::cout << (pattern == "closed-loop" ? "closed-loop simulated request " : "simulated request ")
                      << index << " scheduled at " << scheduled_seconds << " seconds\n";
            return inferserve::load_generator::RequestResult{};
        };
        std::vector<inferserve::load_generator::RequestTimestamps> records;

        if (closed_loop) {
            if (!parse_options(argc, argv, 3, options, false)) {
                print_usage();
                return 1;
            }
            concurrency = 1;
        } else if (pattern == "fixed-rate") {
            if (!parse_options(argc, argv, 4, options, true)) {
                print_usage();
                return 1;
            }
            double rate = 0.0;
            if (!parse_rate(std::string_view(argv[3]), rate)) {
                std::cerr << "rate-per-second must be a number\n";
                return 1;
            }
            configured_rate = rate;
            arrivals = inferserve::load_generator::fixed_rate_arrivals(count, rate);
        } else if (pattern == "burst") {
            if (!parse_options(argc, argv, 3, options, true)) {
                print_usage();
                return 1;
            }
            arrivals = inferserve::load_generator::burst_arrivals(count);
        } else if (pattern == "poisson") {
            if (!parse_options(argc, argv, 5, options, true)) {
                print_usage();
                return 1;
            }
            double rate = 0.0;
            std::uint64_t seed = 0;
            if (!parse_rate(std::string_view(argv[3]), rate) ||
                !parse_integer(std::string_view(argv[4]), seed)) {
                std::cerr << "poisson requires a numeric rate and non-negative integer seed\n";
                return 1;
            }
            configured_rate = rate;
            poisson_seed = seed;
            arrivals = inferserve::load_generator::poisson_arrivals(count, rate, seed);
        } else {
            print_usage();
            return 1;
        }
        if (options.warmup_count > 0 && options.warmup_count >= count) {
            std::cerr << "warmup-count must be less than the total request count\n";
            return 1;
        }

        inferserve::load_generator::BenchmarkMetadata metadata;
        metadata.run_timestamp_utc = utc_timestamp();
        metadata.traffic_pattern = std::string(pattern);
        metadata.mode = closed_loop ? "closed_loop" : "open_loop";
        metadata.transport = options.http_host.empty() ? "simulated" : "http";
        metadata.request_count = count;
        metadata.warmup_count = options.warmup_count;
        metadata.input_size = options.input_size;
        metadata.configured_rate_per_second = configured_rate;
        metadata.scheduled_duration_seconds = closed_loop
                                                 ? std::nullopt
                                                 : std::optional<double>(arrivals.empty() ? 0.0 : arrivals.back());
        metadata.poisson_seed = poisson_seed;
        metadata.concurrency = concurrency;
        metadata.effective_worker_count = closed_loop ? (count == 0 ? 0 : 1) :
            std::min(count, options.open_loop_concurrency);
        if (closed_loop) {
            metadata.max_outstanding_generator_requests = count == 0 ? 0 : 1;
        }
        if (!options.http_host.empty()) {
            metadata.http_host = std::string(options.http_host);
            metadata.http_port = options.http_port;
            metadata.completion_polling_interval_ms =
                static_cast<std::uint64_t>(options.polling_interval.count());
            if (closed_loop) {
                metadata.max_outstanding_admitted_inferences = count == 0 ? 0 : 1;
                metadata.max_concurrent_http_exchanges = count == 0 ? 0 : 1;
            }
        }
        if (!closed_loop) {
            metadata.concurrency = options.open_loop_concurrency;
            metadata.pending_request_queue_capacity =
                inferserve::load_generator::kOpenLoopPendingRequestCapacity;
            const std::size_t workers = *metadata.effective_worker_count;
            if (options.http_host.empty()) {
                metadata.max_outstanding_generator_requests = std::min(
                    count, inferserve::load_generator::kOpenLoopPendingRequestCapacity + workers);
            } else {
                metadata.pending_completion_queue_capacity =
                    inferserve::load_generator::kOpenLoopPendingCompletionCapacity;
                metadata.completion_worker_count = workers;
                metadata.max_outstanding_admitted_inferences = std::min(
                    count, inferserve::load_generator::kOpenLoopPendingCompletionCapacity + (2 * workers));
                metadata.max_concurrent_http_exchanges = std::min(count, 2 * workers);
                metadata.max_outstanding_generator_requests = std::min(
                    count, inferserve::load_generator::kOpenLoopPendingRequestCapacity +
                               inferserve::load_generator::kOpenLoopPendingCompletionCapacity + (2 * workers));
            }
        }
        inferserve::load_generator::collect_benchmark_environment_start(metadata);

        const auto run_started = std::chrono::steady_clock::now();
        const auto cpu_started = process_cpu_seconds();
        if (closed_loop) {
            records = inferserve::load_generator::execute_closed_loop_with_results(count, execute_request);
        } else if (!options.http_host.empty()) {
            records = inferserve::load_generator::execute_open_loop_async_with_results(
                arrivals,
                [&options](std::size_t, double) {
                    return inferserve::load_generator::submit_infer_request(
                        options.http_host, options.http_port, options.polling_interval, options.input_size);
                },
                options.open_loop_concurrency);
        } else {
            records = inferserve::load_generator::execute_open_loop_with_results(
                arrivals, execute_request, options.open_loop_concurrency);
        }
        inferserve::load_generator::collect_benchmark_environment_end(metadata);
        metadata.duration_seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - run_started).count();
        const auto cpu_ended = process_cpu_seconds();
        if (cpu_started.has_value() && cpu_ended.has_value()) {
            metadata.client_user_cpu_seconds = cpu_ended->first - cpu_started->first;
            metadata.client_system_cpu_seconds = cpu_ended->second - cpu_started->second;
            if (metadata.duration_seconds > 0.0) {
                metadata.client_cpu_percent_of_one_core =
                    ((*metadata.client_user_cpu_seconds + *metadata.client_system_cpu_seconds) /
                     metadata.duration_seconds) * 100.0;
            }
        }

        bool has_failed_requests = false;
        for (const auto& record : records) {
            if (record.request_index < options.warmup_count) {
                continue;
            }
            if (record.result.http_status != 0) {
                std::lock_guard lock(output_mutex);
                std::cout << "request " << record.request_index << " HTTP " << record.result.http_status << '\n';
            }
            if (!record.result.success) {
                has_failed_requests = true;
                std::lock_guard lock(output_mutex);
                std::cerr << "request " << record.request_index << " failed: " << record.result.error << '\n';
            }
        }

        if (!options.csv_output_path.empty()) {
            inferserve::load_generator::export_records_csv(
                std::string(options.csv_output_path), records, options.warmup_count);
            inferserve::load_generator::export_benchmark_metadata_json(std::string(options.csv_output_path), metadata);
        }
        const auto dispatch_lags =
            inferserve::load_generator::calculate_dispatch_lags(records, options.warmup_count);
        for (const auto& dispatch_lag : dispatch_lags) {
            std::cout << "request " << dispatch_lag.request_index << " dispatch lag: " << dispatch_lag.milliseconds
                      << " ms\n";
        }
        if (!dispatch_lags.empty()) {
            const auto statistics = inferserve::load_generator::summarize_dispatch_lags(dispatch_lags);
            std::cout << "dispatch lag statistics (ms): mean=" << statistics.mean_ms << " p50=" << statistics.p50_ms
                      << " p95=" << statistics.p95_ms << '\n';
        }

        const auto performance =
            inferserve::load_generator::calculate_performance_statistics(records, options.warmup_count);
        std::cout << "performance statistics:\n";
        std::cout << "load-generator limits: configured concurrency="
                  << (metadata.concurrency.has_value() ? std::to_string(*metadata.concurrency) : "n/a")
                  << ", effective submission/callback workers=" << *metadata.effective_worker_count;
        if (metadata.completion_worker_count.has_value()) {
            std::cout << ", completion workers=" << *metadata.completion_worker_count;
        }
        if (metadata.pending_request_queue_capacity.has_value()) {
            std::cout << ", pending request queue=" << *metadata.pending_request_queue_capacity;
        }
        if (metadata.pending_completion_queue_capacity.has_value()) {
            std::cout << ", pending completion queue=" << *metadata.pending_completion_queue_capacity;
        }
        if (metadata.max_outstanding_admitted_inferences.has_value()) {
            std::cout << ", max outstanding admitted inferences="
                      << *metadata.max_outstanding_admitted_inferences;
        }
        if (metadata.max_concurrent_http_exchanges.has_value()) {
            std::cout << ", max concurrent HTTP exchanges=" << *metadata.max_concurrent_http_exchanges;
        }
        if (metadata.max_outstanding_generator_requests.has_value()) {
            std::cout << ", max outstanding generator requests="
                      << *metadata.max_outstanding_generator_requests;
        }
        std::cout << '\n';
        std::cout << "scheduled arrivals: " << records.size() << " total, "
                  << performance.scheduled_requests << " measured; dispatched/callback starts: "
                  << performance.callbacks_started
                  << "; socket-send attempts: " << performance.socket_send_attempts
                  << "; HTTP admissions (202): " << performance.successful_http_acknowledgements << '\n';
        std::cout << "HTTP transport counts: polling GET requests=" << performance.total_polling_requests
                  << "; established TCP connections=" << performance.total_tcp_connections
                  << "; per admitted inference polls=";
        if (performance.polling_requests_per_admitted_inference.has_value()) {
            std::cout << *performance.polling_requests_per_admitted_inference;
        } else {
            std::cout << "n/a";
        }
        std::cout << "; connections=";
        if (performance.tcp_connections_per_admitted_inference.has_value()) {
            std::cout << *performance.tcp_connections_per_admitted_inference;
        } else {
            std::cout << "n/a";
        }
        std::cout << '\n';
        std::cout << "undispatched arrivals: " << performance.failures.undispatched
                  << "; failed requests: "
                  << (performance.failures.failed + performance.failures.rejected +
                      performance.failures.terminal_failures + performance.failures.missing_completion_results)
                  << '\n';
        std::cout << "queue saturation: pending requests="
                  << performance.pending_request_queue_saturations
                  << " (capacity=" << inferserve::load_generator::kOpenLoopPendingRequestCapacity
                  << "), pending completions=" << performance.pending_completion_queue_saturations
                  << " (capacity=" << inferserve::load_generator::kOpenLoopPendingCompletionCapacity << ")\n";
        if (metadata.client_user_cpu_seconds.has_value() && metadata.client_system_cpu_seconds.has_value() &&
            metadata.client_cpu_percent_of_one_core.has_value()) {
            std::cout << "client CPU: user=" << *metadata.client_user_cpu_seconds
                      << " s system=" << *metadata.client_system_cpu_seconds
                      << " s total=" << *metadata.client_cpu_percent_of_one_core
                      << "% of one core\n";
        } else {
            std::cout << "client CPU: unavailable\n";
        }
        print_latency_summary("scheduled-to-callback-start lag", performance.callback_start_lag_ms);
        print_latency_summary("scheduled-to-socket-send lag", performance.socket_send_lag_ms);
        if (performance.latency_ms.has_value()) {
            std::cout << "request latency from scheduled arrival (ms): p50=" << performance.latency_ms->p50_ms
                      << " p95=" << performance.latency_ms->p95_ms << " p99=" << performance.latency_ms->p99_ms
                      << " samples=" << performance.latency_ms->sample_count << '\n';
        } else {
            std::cout << "request latency from scheduled arrival (ms): n/a\n";
        }
        print_rate("successful goodput (per measured outcome window)",
                   performance.throughput_requests_per_second);
        print_rate("offered rate (scheduled requests)", performance.offered_requests_per_second);
        print_rate("HTTP acknowledgement rate (successful 2xx; 202 means admitted, not inference complete)",
                   performance.http_acknowledgements_per_second);
        std::cout << "request failures: failed=" << performance.failures.failed
                  << " rejected=" << performance.failures.rejected
                  << " terminal_failures=" << performance.failures.terminal_failures
                  << " missing_completion_results="
                  << performance.failures.missing_completion_results
                  << " undispatched=" << performance.failures.undispatched << '\n';
        if (has_failed_requests) {
            return 2;
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
