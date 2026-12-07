#include "performance_stats.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace inferserve::load_generator {
namespace {

double nearest_rank_percentile(const std::vector<double>& sorted_values, double percentile)
{
    const auto rank = static_cast<std::size_t>(std::ceil(percentile * static_cast<double>(sorted_values.size())));
    return sorted_values[rank - 1];
}

LatencyPercentiles summarize_latencies(std::vector<double> samples)
{
    std::sort(samples.begin(), samples.end());
    return LatencyPercentiles{samples.size(), nearest_rank_percentile(samples, 0.50),
                              nearest_rank_percentile(samples, 0.95),
                              nearest_rank_percentile(samples, 0.99)};
}

bool has_http_result(const RequestResult& result)
{
    return result.http_status != 0 || !result.error.empty();
}

bool is_successful_http_acknowledgement(const RequestResult& result)
{
    return result.http_acknowledged ||
        (result.success && result.http_status == 202);
}

}  // namespace

PerformanceStatistics calculate_performance_statistics(
    const std::vector<RequestTimestamps>& records,
    std::size_t warmup_count)
{
    PerformanceStatistics statistics;
    if (warmup_count > records.size()) {
        warmup_count = records.size();
    }
    statistics.scheduled_requests = records.size() - warmup_count;
    if (statistics.scheduled_requests == 0) {
        return statistics;
    }

    using Clock = std::chrono::steady_clock;
    Clock::time_point measurement_start = warmup_count == 0
                                              ? records.front().generator_start
                                              : Clock::time_point{};
    Clock::time_point earliest_scheduled = warmup_count == 0
                                               ? records.front().scheduled_arrival
                                               : Clock::time_point{};
    Clock::time_point latest_scheduled = warmup_count == 0
                                             ? records.front().scheduled_arrival
                                             : Clock::time_point{};
    Clock::time_point latest_outcome = records.front().generator_start;
    bool has_measured_outcome = false;
    bool has_http_attempt = false;
    std::vector<double> latency_samples_ms;
    latency_samples_ms.reserve(statistics.scheduled_requests);
    std::vector<double> callback_lag_samples_ms;
    std::vector<double> socket_send_lag_samples_ms;
    std::size_t admitted_polling_requests = 0;
    std::size_t admitted_tcp_connections = 0;
    bool has_measured_request = false;

    for (const RequestTimestamps& record : records) {
        if (record.request_index < warmup_count) {
            continue;
        }
        if (!has_measured_request) {
            if (warmup_count > 0) {
                measurement_start = record.scheduled_arrival;
                earliest_scheduled = record.scheduled_arrival;
                latest_scheduled = record.scheduled_arrival;
            }
            has_measured_request = true;
        }
        earliest_scheduled = std::min(earliest_scheduled, record.scheduled_arrival);
        latest_scheduled = std::max(latest_scheduled, record.scheduled_arrival);
        latest_outcome = has_measured_outcome
                             ? std::max(latest_outcome, record.completion)
                             : record.completion;
        has_measured_outcome = true;

        statistics.pending_request_queue_saturations += record.pending_request_queue_saturated;
        statistics.pending_completion_queue_saturations += record.pending_completion_queue_saturated;
        statistics.total_polling_requests += record.result.polling_request_count;
        statistics.total_tcp_connections += record.result.tcp_connection_count;

        if (!record.result.dispatched) {
            ++statistics.failures.undispatched;
            continue;
        }

        ++statistics.callbacks_started;
        callback_lag_samples_ms.push_back(std::chrono::duration<double, std::milli>(
            record.actual_send - record.scheduled_arrival).count());
        if (record.socket_send.has_value()) {
            ++statistics.socket_send_attempts;
            socket_send_lag_samples_ms.push_back(std::chrono::duration<double, std::milli>(
                *record.socket_send - record.scheduled_arrival).count());
        }

        if (record.result.success && record.completion >= record.actual_send) {
            ++statistics.completed_requests;
            if (record.completion >= record.scheduled_arrival) {
                latency_samples_ms.push_back(
                    std::chrono::duration<double, std::milli>(record.completion - record.scheduled_arrival).count());
            }
        }

        has_http_attempt = has_http_attempt || has_http_result(record.result);
        if (is_successful_http_acknowledgement(record.result)) {
            ++statistics.successful_http_acknowledgements;
            admitted_polling_requests += record.result.polling_request_count;
            admitted_tcp_connections += record.result.tcp_connection_count;
        }
        if (!record.result.success) {
            if (record.result.completion_result_missing) {
                ++statistics.failures.missing_completion_results;
            } else if (record.result.terminal_failure) {
                ++statistics.failures.terminal_failures;
            } else if (record.result.http_status != 0) {
                ++statistics.failures.rejected;
            } else {
                ++statistics.failures.failed;
            }
        }
    }

    if (!latency_samples_ms.empty()) {
        statistics.latency_ms = summarize_latencies(std::move(latency_samples_ms));
    }
    if (!callback_lag_samples_ms.empty()) {
        statistics.callback_start_lag_ms = summarize_latencies(std::move(callback_lag_samples_ms));
    }
    if (!socket_send_lag_samples_ms.empty()) {
        statistics.socket_send_lag_ms = summarize_latencies(std::move(socket_send_lag_samples_ms));
    }
    if (statistics.successful_http_acknowledgements > 0) {
        const double admitted = static_cast<double>(statistics.successful_http_acknowledgements);
        statistics.polling_requests_per_admitted_inference =
            static_cast<double>(admitted_polling_requests) / admitted;
        statistics.tcp_connections_per_admitted_inference =
            static_cast<double>(admitted_tcp_connections) / admitted;
    }

    if (statistics.scheduled_requests >= 2) {
        const auto schedule_span = latest_scheduled - measurement_start;
        const auto arrival_span = latest_scheduled - earliest_scheduled;
        const auto average_interval =
            arrival_span / static_cast<Clock::duration::rep>(statistics.scheduled_requests - 1);
        const auto offered_window = schedule_span + average_interval;
        if (offered_window > Clock::duration::zero()) {
            const double seconds = std::chrono::duration<double>(offered_window).count();
            statistics.offered_requests_per_second =
                static_cast<double>(statistics.scheduled_requests) / seconds;
        }
    }

    if (has_measured_outcome && statistics.scheduled_requests >= 2 &&
        latest_scheduled > earliest_scheduled) {
        const auto elapsed = warmup_count == 0
                                 ? latest_outcome - measurement_start
                                 : latest_outcome - earliest_scheduled;
        if (elapsed > Clock::duration::zero()) {
            const double seconds = std::chrono::duration<double>(elapsed).count();
            statistics.throughput_requests_per_second =
                static_cast<double>(statistics.completed_requests) / seconds;
            if (has_http_attempt) {
                statistics.http_acknowledgements_per_second =
                    static_cast<double>(statistics.successful_http_acknowledgements) / seconds;
            }
        }
    }

    return statistics;
}

}  // namespace inferserve::load_generator
