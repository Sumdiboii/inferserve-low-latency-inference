#include <inferserve/onnx_runtime_backend.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using Timings = inferserve::OnnxRuntimeBackend::InferenceTimings;

double percentile(std::vector<double> values, double quantile)
{
    std::sort(values.begin(), values.end());
    const auto rank = static_cast<std::size_t>(std::ceil(quantile * values.size()));
    return values[std::max<std::size_t>(rank, 1U) - 1U];
}

std::vector<double> extract(const std::vector<Timings>& samples,
                            std::chrono::nanoseconds Timings::*field)
{
    std::vector<double> result;
    result.reserve(samples.size());
    for (const Timings& sample : samples) {
        result.push_back(static_cast<double>((sample.*field).count()) / 1'000.0);
    }
    return result;
}

void print_summary(const char* name, const std::vector<double>& values)
{
    double sum = 0.0;
    for (const double value : values) {
        sum += value;
    }
    std::cout << name << " mean_us=" << sum / static_cast<double>(values.size())
              << " p50_us=" << percentile(values, 0.50)
              << " p95_us=" << percentile(values, 0.95) << '\n';
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 6) {
        std::cerr << "usage: inferserve_onnx_stage_profile MODEL INPUT_SIZE WARMUP ITERATIONS CSV_PATH\n";
        return 2;
    }

    try {
        const std::string model_path = argv[1];
        const std::size_t input_size = static_cast<std::size_t>(std::stoull(argv[2]));
        const std::size_t warmup = static_cast<std::size_t>(std::stoull(argv[3]));
        const std::size_t iterations = static_cast<std::size_t>(std::stoull(argv[4]));
        const std::string csv_path = argv[5];
        if (input_size == 0 || input_size > 4096 || iterations == 0) {
            throw std::invalid_argument("input size must be 1..4096 and iterations must be positive");
        }

        inferserve::OnnxRuntimeBackend backend(model_path);
        backend.load();
        inferserve::Batch batch{inferserve::Data(input_size, 1.0F)};
        std::vector<Timings> samples;
        samples.reserve(iterations);
        double output_checksum = 0.0;
        bool collect_timings = false;
        backend.set_timing_callback([&samples, &collect_timings](const Timings& timing) {
            if (collect_timings) {
                samples.push_back(timing);
            }
        });

        for (std::size_t index = 0; index < warmup; ++index) {
            const inferserve::InferenceResults outputs = backend.infer(batch);
            for (const inferserve::Data& output : outputs) {
                for (const float value : output) {
                    output_checksum += static_cast<double>(value);
                }
            }
        }
        collect_timings = true;
        for (std::size_t index = 0; index < iterations; ++index) {
            const inferserve::InferenceResults outputs = backend.infer(batch);
            for (const inferserve::Data& output : outputs) {
                for (const float value : output) {
                    output_checksum += static_cast<double>(value);
                }
            }
        }

        const std::vector<double> pack = extract(samples, &Timings::input_pack);
        const std::vector<double> runtime = extract(samples, &Timings::runtime_call);
        const std::vector<double> scatter = extract(samples, &Timings::output_scatter);
        const std::vector<double> total = extract(samples, &Timings::total);
        std::ofstream csv(csv_path);
        if (!csv) {
            throw std::runtime_error("could not open profile CSV output");
        }
        csv << "iteration,input_pack_ns,runtime_call_ns,output_scatter_ns,total_ns\n";
        for (std::size_t index = 0; index < samples.size(); ++index) {
            const Timings& sample = samples[index];
            csv << index << ',' << sample.input_pack.count() << ',' << sample.runtime_call.count()
                << ',' << sample.output_scatter.count() << ',' << sample.total.count() << '\n';
        }
        if (!csv) {
            throw std::runtime_error("failed while writing profile CSV output");
        }
        std::cout << "iterations=" << iterations << " warmup=" << warmup
                  << " batch_size=1 input_elements=" << input_size << '\n';
        print_summary("input_pack", pack);
        print_summary("runtime_call", runtime);
        print_summary("output_scatter", scatter);
        print_summary("total_backend_call", total);
        std::cout << "output_checksum=" << output_checksum << '\n';
        std::cout << "raw_csv=" << csv_path << '\n';
    } catch (const std::exception& error) {
        std::cerr << "ONNX Runtime stage profile failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
