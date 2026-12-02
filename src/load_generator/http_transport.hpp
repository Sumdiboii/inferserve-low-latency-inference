#pragma once

#include "open_loop_executor.hpp"

#include <chrono>
#include <cstdint>
#include <string_view>

namespace inferserve::load_generator {

inline constexpr std::chrono::milliseconds kHttpCompletionPollingInterval{10};

[[nodiscard]] RequestResult send_infer_request(std::string_view host, std::uint16_t port);
[[nodiscard]] RequestSubmission submit_infer_request(std::string_view host, std::uint16_t port);

}  // namespace inferserve::load_generator
