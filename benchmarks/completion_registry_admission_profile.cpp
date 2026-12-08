#include <inferserve/completion_registry.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kRegistryCapacity = 4096;
constexpr std::size_t kWarmup = 200;
constexpr std::size_t kIterations = 3000;
constexpr std::size_t kRepetitions = 5;
constexpr std::uint64_t kMeasuredRequestId = 1'000'000'000;

double percentile(std::vector<double> values, double quantile)
{
    std::sort(values.begin(), values.end());
    const auto rank = static_cast<std::size_t>(std::ceil(quantile * values.size()));
    return values[std::max<std::size_t>(rank, 1U) - 1U];
}

void seed_terminal_records(inferserve::CompletionRegistry& registry, std::size_t count)
{
    for (std::size_t index = 0; index < count; ++index) {
        registry.record_terminal(inferserve::RequestId(index + 1), inferserve::Status::Success);
    }
}

std::vector<double> measure(inferserve::CompletionRegistry& registry, std::size_t terminal_count,
                            std::size_t repetition, std::ofstream& csv)
{
    const inferserve::RequestId measured_id(kMeasuredRequestId);
    std::vector<double> samples;
    samples.reserve(kIterations);
    const auto one_sample = [&registry, measured_id, terminal_count, repetition, &csv](
                                std::size_t iteration, bool warmup,
                                std::vector<double>& measured_samples) {
        const auto started = Clock::now();
        registry.record_pending(measured_id);
        const auto finished = Clock::now();
        registry.remove_pending(measured_id);
        if (!warmup) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                finished - started);
            csv << terminal_count << ',' << repetition << ',' << iteration << ','
                << elapsed.count() << '\n';
            measured_samples.push_back(static_cast<double>(elapsed.count()));
        }
    };

    for (std::size_t iteration = 0; iteration < kWarmup; ++iteration) {
        one_sample(iteration, true, samples);
    }
    for (std::size_t iteration = 0; iteration < kIterations; ++iteration) {
        one_sample(iteration, false, samples);
    }
    return samples;
}

double mean(const std::vector<double>& values)
{
    return std::accumulate(values.begin(), values.end(), 0.0) /
        static_cast<double>(values.size());
}

double median(std::vector<double> values)
{
    return percentile(std::move(values), 0.50);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::cerr << "usage: inferserve_completion_registry_profile OUTPUT_CSV\n";
        return 2;
    }

    try {
        const std::string csv_path = argv[1];
        std::ofstream csv(csv_path);
        if (!csv) {
            throw std::runtime_error("could not open profile CSV output");
        }
        csv << "live_terminal_records,repetition,iteration,record_pending_ns\n";

        const std::vector<std::size_t> live_record_counts{0, 256, 1024, kRegistryCapacity};
        std::vector<std::vector<double>> means_by_condition(live_record_counts.size());
        std::vector<std::vector<double>> p50_by_condition(live_record_counts.size());
        std::vector<std::vector<double>> p95_by_condition(live_record_counts.size());
        std::mt19937 random(20261208);
        for (std::size_t repetition = 1; repetition <= kRepetitions; ++repetition) {
            std::vector<std::size_t> order(live_record_counts.size());
            for (std::size_t index = 0; index < order.size(); ++index) {
                order[index] = index;
            }
            std::shuffle(order.begin(), order.end(), random);
            for (const std::size_t condition : order) {
                const std::size_t terminal_count = live_record_counts[condition];
                inferserve::CompletionRegistry registry(
                    kRegistryCapacity, std::chrono::hours(24));
                seed_terminal_records(registry, terminal_count);

                const std::vector<double> samples = measure(
                    registry, terminal_count, repetition, csv);
                if (!csv) {
                    throw std::runtime_error("failed while writing profile CSV output");
                }
                means_by_condition[condition].push_back(mean(samples));
                p50_by_condition[condition].push_back(percentile(samples, 0.50));
                p95_by_condition[condition].push_back(percentile(samples, 0.95));
            }
        }

        std::cout << "registry_capacity=" << kRegistryCapacity
                  << " warmup_per_run=" << kWarmup
                  << " measured_per_run=" << kIterations
                  << " repetitions=" << kRepetitions << '\n';
        for (std::size_t condition = 0; condition < live_record_counts.size(); ++condition) {
            std::cout << "live_terminal_records=" << live_record_counts[condition]
                      << " median_run_mean_ns=" << median(means_by_condition[condition])
                      << " run_mean_range_ns=["
                      << *std::min_element(means_by_condition[condition].begin(),
                                           means_by_condition[condition].end())
                      << ','
                      << *std::max_element(means_by_condition[condition].begin(),
                                           means_by_condition[condition].end())
                      << "] median_p50_ns=" << median(p50_by_condition[condition])
                      << " median_p95_ns=" << median(p95_by_condition[condition]) << '\n';
        }
        std::cout << "raw_csv=" << csv_path << '\n';
    } catch (const std::exception& error) {
        std::cerr << "completion registry profile failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
