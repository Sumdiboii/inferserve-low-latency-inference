#pragma once

#include "open_loop_executor.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace inferserve::load_generator {

inline constexpr std::chrono::milliseconds kHttpCompletionPollingInterval{10};

[[nodiscard]] RequestResult send_infer_request(
    std::string_view host, std::uint16_t port,
    std::chrono::milliseconds polling_interval = kHttpCompletionPollingInterval,
    std::size_t input_size = 2);
[[nodiscard]] RequestSubmission submit_infer_request(
    std::string_view host, std::uint16_t port,
    std::chrono::milliseconds polling_interval = kHttpCompletionPollingInterval,
    std::size_t input_size = 2);

}  // namespace inferserve::load_generator
