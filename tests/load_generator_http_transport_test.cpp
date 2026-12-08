#include <gtest/gtest.h>

#include "closed_loop_executor.hpp"
#include "http_transport.hpp"
#include "open_loop_executor.hpp"

#include <inferserve/backend.hpp>
#include <inferserve/completion_registry.hpp>
#include <inferserve/http_server.hpp>
#include <inferserve/request_admission.hpp>
#include <inferserve/request_admission.hpp>
#include <inferserve/server_runtime.hpp>

#include <chrono>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <sys/socket.h>
#include <netinet/in.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

class RecordingBackend final : public inferserve::Backend {
public:
    void load() override {}

    [[nodiscard]] inferserve::InferenceResults infer(const inferserve::Batch& batch) override
    {
        {
            std::lock_guard lock(mutex_);
            inference_count_ += batch.size();
            if (!batch.empty()) {
                last_input_size_ = batch.front().size();
            }
        }
        condition_.notify_all();
        return std::vector<inferserve::Data>(batch.size(), inferserve::Data{1.0F});
    }

    [[nodiscard]] std::size_t max_batch_size() const override { return 8; }
    [[nodiscard]] std::string_view name() const noexcept override { return "recording"; }

    [[nodiscard]] bool wait_for_inferences(std::size_t count)
    {
        std::unique_lock lock(mutex_);
        return condition_.wait_for(lock, std::chrono::seconds(2), [&] { return inference_count_ >= count; });
    }

    [[nodiscard]] std::size_t last_input_size() const
    {
        std::lock_guard lock(mutex_);
        return last_input_size_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::size_t inference_count_ = 0;
    std::size_t last_input_size_ = 0;
};

class FailingBackend final : public inferserve::Backend {
public:
    void load() override {}
    [[nodiscard]] inferserve::InferenceResults infer(const inferserve::Batch&) override
    {
        throw std::runtime_error("backend failed");
    }
    [[nodiscard]] std::size_t max_batch_size() const override { return 8; }
    [[nodiscard]] std::string_view name() const noexcept override { return "failing"; }
};

TEST(HttpTransport, SendsOpenAndClosedLoopRequestsThroughServerRuntime)
{
    RecordingBackend backend;
    inferserve::ServerRuntime runtime(backend, 0);
    std::atomic<bool> shutdown_requested{false};
    std::thread server_thread([&] { runtime.run(&shutdown_requested); });

    const auto send_request = [&](std::size_t, double) {
        return inferserve::load_generator::send_infer_request("127.0.0.1", runtime.port());
    };
    const auto submit_request = [&](std::size_t, double) {
        return inferserve::load_generator::submit_infer_request("127.0.0.1", runtime.port());
    };
    const auto open_records = inferserve::load_generator::execute_open_loop_async_with_results(
        std::vector<double>(8, 0.0), submit_request, 4);
    const auto closed_records = inferserve::load_generator::execute_closed_loop_with_results(1, send_request);

    const bool backend_processed_requests = backend.wait_for_inferences(9);
    shutdown_requested.store(true, std::memory_order_relaxed);
    server_thread.join();

    ASSERT_EQ(open_records.size(), 8);
    ASSERT_EQ(closed_records.size(), 1);
    for (const auto& record : open_records) {
        EXPECT_TRUE(record.result.success) << record.result.error;
        EXPECT_EQ(record.result.http_status, 200);
        EXPECT_TRUE(record.result.http_acknowledged);
        EXPECT_GT(record.result.polling_request_count, 0);
        EXPECT_EQ(record.result.tcp_connection_count,
                  record.result.polling_request_count + 1);
        EXPECT_TRUE(record.result.server_batch_size.has_value());
        EXPECT_TRUE(record.result.server_queue_wait_ns.has_value());
        EXPECT_TRUE(record.result.server_batch_wait_ns.has_value());
        EXPECT_TRUE(record.result.server_dispatch_wait_ns.has_value());
        EXPECT_TRUE(record.result.server_execution_ns.has_value());
        EXPECT_LE(record.scheduled_arrival, record.actual_send);
        EXPECT_LE(record.actual_send, record.completion);
    }
    EXPECT_TRUE(closed_records.front().result.success) << closed_records.front().result.error;
    EXPECT_EQ(closed_records.front().result.http_status, 200);
    EXPECT_TRUE(closed_records.front().result.http_acknowledged);
    EXPECT_GT(closed_records.front().result.polling_request_count, 0);
    EXPECT_EQ(closed_records.front().result.tcp_connection_count,
              closed_records.front().result.polling_request_count + 1);
    EXPECT_TRUE(backend_processed_requests);
    EXPECT_LE(closed_records.front().scheduled_arrival, closed_records.front().actual_send);
    EXPECT_LE(closed_records.front().actual_send, closed_records.front().completion);
}

TEST(HttpTransport, SendsConfiguredInputShapeThroughTheRealServerPath)
{
    RecordingBackend backend;
    inferserve::ServerRuntime runtime(backend, 0);
    std::atomic<bool> shutdown_requested{false};
    std::thread server_thread([&] { runtime.run(&shutdown_requested); });

    const auto result = inferserve::load_generator::send_infer_request(
        "127.0.0.1", runtime.port(), std::chrono::milliseconds(1), 128);
    shutdown_requested.store(true, std::memory_order_relaxed);
    server_thread.join();

    EXPECT_TRUE(result.success) << result.error;
    EXPECT_EQ(backend.last_input_size(), 128U);
}

TEST(HttpTransport, RejectsNonPositiveCompletionPollingInterval)
{
    const auto submission = inferserve::load_generator::submit_infer_request(
        "127.0.0.1", 1, std::chrono::milliseconds::zero());

    EXPECT_FALSE(submission.result.success);
    EXPECT_NE(submission.result.error.find("polling interval must be positive"), std::string::npos);
}

TEST(HttpTransport, RecordsTerminalInferenceFailure)
{
    FailingBackend backend;
    inferserve::ServerRuntime runtime(backend, 0);
    std::atomic<bool> shutdown_requested{false};
    std::thread server_thread([&] { runtime.run(&shutdown_requested); });

    const auto result = inferserve::load_generator::send_infer_request(
        "127.0.0.1", runtime.port());
    shutdown_requested.store(true, std::memory_order_relaxed);
    server_thread.join();

    EXPECT_FALSE(result.success) << result.error;
    EXPECT_EQ(result.http_status, 502) << result.error;
    EXPECT_TRUE(result.terminal_failure) << result.error;
    EXPECT_NE(result.error.find("terminal inference failure"), std::string::npos) << result.error;
}

TEST(HttpTransport, ReportsEvictedCompletionRecordAsExplicitFailure)
{
    inferserve::CompletionRegistry registry(1, std::chrono::minutes(1));
    inferserve::RequestAdmission admission(2, nullptr, &registry);
    inferserve::HttpServer server(admission, 0, &registry);
    std::thread server_thread([&server] { server.run(); });

    auto submission =
        inferserve::load_generator::submit_infer_request("127.0.0.1", server.port());
    if (!submission.await_completion) {
        server.stop();
        server_thread.join();
        FAIL() << submission.result.error;
        return;
    }

    registry.record_terminal(inferserve::RequestId(1), inferserve::Status::Success);
    registry.record_terminal(inferserve::RequestId(2), inferserve::Status::Success);
    const auto result = submission.await_completion();

    inferserve::Request queued(inferserve::RequestId(0), {});
    (void)admission.try_pop(queued);
    server.stop();
    server_thread.join();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.http_status, 404);
    EXPECT_FALSE(result.terminal_failure);
    EXPECT_TRUE(result.completion_result_missing);
    EXPECT_NE(result.error.find("completion result unavailable"), std::string::npos);
    EXPECT_NE(result.error.find("been evicted"), std::string::npos);
}

TEST(HttpTransport, RecordsRejectedHttpResponseAsFailure)
{
    inferserve::RequestAdmission admission(1);
    admission.shutdown();
    inferserve::HttpServer server(admission, 0);
    std::thread server_thread([&] { server.run(); });

    const auto result = inferserve::load_generator::send_infer_request("127.0.0.1", server.port());
    server.stop();
    server_thread.join();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.http_status, 503);
    EXPECT_NE(result.error.find("server is shutting down"), std::string::npos);
}

TEST(HttpTransport, RecordsMalformedAdmissionResponse)
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in address{};
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_family = AF_INET;
    address.sin_port = 0;
    ASSERT_EQ(::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listener, 1), 0);
    socklen_t address_length = sizeof(address);
    ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length), 0);
    const std::uint16_t port = ntohs(address.sin_port);

    std::thread server([listener] {
        const int client = ::accept(listener, nullptr, nullptr);
        if (client >= 0) {
            char buffer[512];
            ::recv(client, buffer, sizeof(buffer), 0);
            const char response[] =
                "HTTP/1.1 202 Accepted\r\nContent-Type: application/json\r\n"
                "Content-Length: 2\r\nConnection: close\r\n\r\n{}";
            ::send(client, response, sizeof(response) - 1, 0);
            ::close(client);
        }
        ::close(listener);
    });

    const auto result = inferserve::load_generator::send_infer_request("127.0.0.1", port);
    server.join();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.http_status, 202);
    EXPECT_NE(result.error.find("missing request_id"), std::string::npos);
}

TEST(HttpTransport, RejectsRequestIdWithTrailingCharacters)
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in address{};
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_family = AF_INET;
    address.sin_port = 0;
    ASSERT_EQ(::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listener, 1), 0);
    socklen_t address_length = sizeof(address);
    ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length), 0);
    const std::uint16_t port = ntohs(address.sin_port);

    std::thread server([listener] {
        const int client = ::accept(listener, nullptr, nullptr);
        if (client >= 0) {
            char buffer[512];
            ::recv(client, buffer, sizeof(buffer), 0);
            const char response[] =
                "HTTP/1.1 202 Accepted\r\nContent-Type: application/json\r\n"
                "Content-Length: 23\r\nConnection: close\r\n\r\n{\"request_id\":1abc}";
            ::send(client, response, sizeof(response) - 1, 0);
            ::close(client);
        }
        ::close(listener);
    });

    const auto result = inferserve::load_generator::send_infer_request("127.0.0.1", port);
    server.join();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.http_status, 202);
    EXPECT_NE(result.error.find("missing request_id"), std::string::npos);
}

TEST(HttpTransport, RecordsConnectionFailure)
{
    std::uint16_t closed_port = 0;
    {
        inferserve::RequestAdmission admission(1);
        inferserve::HttpServer server(admission, 0);
        closed_port = server.port();
    }
    const auto result = inferserve::load_generator::send_infer_request("127.0.0.1", closed_port);

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.http_status, 0);
    EXPECT_NE(result.error.find("could not connect to HTTP server"), std::string::npos);
}

TEST(HttpTransport, TimesOutPollingPendingCompletion)
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in address{};
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_family = AF_INET;
    address.sin_port = 0;
    ASSERT_EQ(::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listener, 16), 0);
    socklen_t address_length = sizeof(address);
    ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length), 0);
    const std::uint16_t port = ntohs(address.sin_port);

    std::thread server([listener] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(7);
        int index = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            pollfd event{listener, POLLIN, 0};
            const int ready = ::poll(&event, 1, 100);
            if (ready <= 0) {
                continue;
            }
            const int client = ::accept(listener, nullptr, nullptr);
            if (client < 0) {
                break;
            }
            char buffer[1024];
            ::recv(client, buffer, sizeof(buffer), 0);
            if (index == 0) {
                const char response[] =
                    "HTTP/1.1 202 Accepted\r\nContent-Type: application/json\r\n"
                    "Content-Length: 19\r\nConnection: close\r\n\r\n{\"request_id\":1}";
                ::send(client, response, sizeof(response) - 1, 0);
            } else {
                const char response[] =
                    "HTTP/1.1 202 Accepted\r\nContent-Type: application/json\r\n"
                    "Content-Length: 21\r\nConnection: close\r\n\r\n{\"state\":\"pending\"}";
                ::send(client, response, sizeof(response) - 1, 0);
            }
            ::close(client);
            ++index;
        }
        ::close(listener);
    });

    const auto started = std::chrono::steady_clock::now();
    const auto result = inferserve::load_generator::send_infer_request("127.0.0.1", port);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    server.join();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.http_status, 0);
    EXPECT_NE(result.error.find("timed out polling"), std::string::npos);
    EXPECT_GE(elapsed, std::chrono::seconds(5));
    EXPECT_LT(elapsed, std::chrono::seconds(8));
}

TEST(HttpTransport, TimesOutWhenServerDoesNotRespond)
{
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    ASSERT_EQ(::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);
    ASSERT_EQ(::listen(listener, 1), 0);

    socklen_t address_length = sizeof(address);
    ASSERT_EQ(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &address_length), 0);
    const auto port = ntohs(address.sin_port);

    std::thread server([listener] {
        const int client = ::accept(listener, nullptr, nullptr);
        if (client >= 0) {
            char buffer[256];
            while (::recv(client, buffer, sizeof(buffer), 0) > 0) {
            }
            ::close(client);
        }
        ::close(listener);
    });

    const auto started = std::chrono::steady_clock::now();
    const auto result = inferserve::load_generator::send_infer_request("127.0.0.1", port);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    server.join();

    EXPECT_FALSE(result.success);
    EXPECT_EQ(result.http_status, 0);
    EXPECT_NE(result.error.find("timed out waiting for HTTP response"), std::string::npos);
    EXPECT_GE(elapsed, std::chrono::seconds(1));
    EXPECT_LT(elapsed, std::chrono::seconds(5));
}

}  // namespace
