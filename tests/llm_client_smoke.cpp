// AriaAgent — functional smoke test for the Mira-backed LLM client.
//
// Spins up a real Mira HTTP server on 127.0.0.1 (port 0), points
// OpenAiCompatClient at it, and exercises URL/Host handling, buffered and
// streamed completions, HTTP errors, cancellation and TLS rejection.
#include "agent/llm_client.hpp"
#include "agent/model.hpp"

#include <mira/core/event_loop.hpp>
#include <mira/core/task.hpp>
#include <mira/core/task_scope.hpp>
#include <mira/http/connection.hpp>
#include <mira/http/message.hpp>
#include <mira/transport/tcp.hpp>

#include <cstdio>
#include <future>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Mira::OperationOptions;
using Mira::Result;
using Mira::Task;
using Mira::transport::tcp::Listener;
using Mira::transport::tcp::Socket;

std::string_view body_text(std::span<const std::byte> body) {
    return {reinterpret_cast<const char*>(body.data()), body.size()};
}

// One mock server thread: accept loop + per-connection request handling on
// a private EventLoop. Shuts down when the caller requests stop.
struct MockServer {
    std::thread thread;
    std::promise<std::uint16_t> port_promise;
    std::stop_source stop;

    void start() {
        thread = std::thread([this] {
            auto loop = Mira::EventLoop::create();
            if (!loop) { port_promise.set_value(0); return; }
            auto listener = Listener::bind(*loop,
                Mira::transport::Endpoint::loopback(0));
            if (!listener) { port_promise.set_value(0); return; }
            port_promise.set_value(listener->local_endpoint().port());

            Mira::TaskScope scope;
            // Named lambda on purpose: a coroutine called on a temporary
            // closure would leave the frame's `this` dangling after the
            // full expression ends.
            auto accept_root = [&]() -> Task<void> {
                for (;;) {
                    auto peer = co_await listener->accept(
                        OperationOptions{.stop = stop.get_token()});
                    if (!peer) break;
                    scope.spawn(handle(std::move(*peer)));
                }
                co_await scope.join();
            };
            auto root = accept_root();
            (void)loop->run_until_complete(std::move(root));
        });
    }

    static Task<void> handle(Socket socket) {
        const auto endpoint = socket.local_endpoint();
        if (!endpoint) co_return;
        auto handler = [host = endpoint->to_string()](const Mira::http::Request& request,
                          Mira::http::ResponseWriter<Socket>& writer,
                          std::span<const std::byte> body) -> Task<Result<void>> {
            const bool wants_stream =
                body_text(body).find("\"stream\":true") != std::string_view::npos;
            Mira::http::Response response;
            response.status = 200;
            if (request.method != Mira::http::Method::post ||
                request.headers.count("Host") != 1 || request.headers.get("Host") != host ||
                request.headers.get("Authorization") != "Bearer test-key" ||
                request.headers.get("Content-Type") != "application/json" ||
                request.headers.get("Accept") != (wants_stream ? "text/event-stream" : "application/json")) {
                response.status = 400;
                co_return co_await writer.send(response);
            }
            if (request.target == "/error/chat/completions") {
                response.status = 429;
                constexpr std::string_view payload = R"({"error":{"message":"quota exceeded"}})";
                co_return co_await writer.send(response, std::as_bytes(std::span{payload}));
            }
            if (request.target == "/bad-stream/chat/completions") {
                response.status = 503;
                constexpr std::string_view payload = "data: [DONE]\n\n";
                co_return co_await writer.send(response, std::as_bytes(std::span{payload}));
            }
            if (request.target == "/cancel/chat/completions") {
                // Both events may be delivered in the same body slice.
                constexpr std::string_view payload =
                    R"(data: {"choices":[{"delta":{"content":"first"}}]})" "\n\ndata: [DONE]\n\n";
                co_return co_await writer.send(response, std::as_bytes(std::span{payload}));
            }
            if (request.target != "/v1/chat/completions" &&
                request.target != "/chat/completions?api-version=1") {
                response.status = 404;
                co_return co_await writer.send(response);
            }
            if (!wants_stream) {
                constexpr std::string_view payload =
                    R"({"choices":[{"message":{"content":"hello from Mira"}}]})";
                response.headers.append("Content-Type", "application/json");
                co_return co_await writer.send(response, std::as_bytes(std::span{payload}));
            }
            response.headers.append("Content-Type", "text/event-stream");
            auto started = co_await writer.send_head_chunked(response);
            if (!started) co_return started;
            constexpr std::string_view frames[] = {
                "data: {\"choices\":[{\"delta\":{\"content\":\"he",
                "l\"}}]}\r\n\r\ndata: broken json\n\n",
                "data: {\"choices\":[{\"delta\":{\"content\":\"lo\"}}]}\n\n",
                R"(data: {"choices":[{"delta":{"content":null,"tool_calls":[{"index":0,"id":"case","function":{"name":"calculator","arguments":"{"}}]}}]})" "\n\n",
                R"(data: {"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"}"}}]}}]})" "\n\n",
                "data: [DONE]\n\n",
            };
            for (auto frame : frames) {
                auto sent = co_await writer.write(std::as_bytes(std::span{frame}));
                if (!sent) co_return sent;
            }
            co_return co_await writer.finish();
        };
        (void)co_await Mira::http::serve_connection(socket, handler);
    }

    [[nodiscard]] std::uint16_t wait_port() {
        return port_promise.get_future().get();
    }

    ~MockServer() {
        stop.request_stop();
        if (thread.joinable()) thread.join();
    }
};

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}

void expect_error(auto action, std::string_view message, const char* what) {
    try {
        action();
        check(false, what);
    } catch (const std::exception& error) {
        const bool matched = std::string_view(error.what()).find(message) != std::string_view::npos;
        if (!matched) std::printf("Unexpected error: %s\n", error.what());
        check(matched, what);
    }
}

}  // namespace

int main() {
    MockServer server;
    server.start();
    const std::uint16_t port = server.wait_port();
    if (port == 0) {
        std::printf("[FAIL] mock server failed to start\n");
        return 1;
    }

    agent::LlmClient::Config cfg;
    const std::string origin = "http://127.0.0.1:" + std::to_string(port);
    cfg.base_url = origin + "/v1";
    cfg.timeout_sec = 3;
    cfg.api_key = "test-key";
    cfg.model = "mock-model";
    agent::OpenAiCompatClient client{cfg};

    agent::MessageList messages;
    messages.push_back(agent::ChatMessage{agent::Role::User, "hi", {}});

    // 1. Non-streaming completion.
    try {
        const std::string content = client.complete(messages);
        check(content == "hello from Mira",
              "complete() sends POST, URL-derived Host with port, auth and JSON headers");
        auto explicit_url = cfg;
        explicit_url.base_url = " " + origin + "/v1/chat/completions/// ";
        check(agent::OpenAiCompatClient{explicit_url}.complete(messages) == content,
              "an explicit completion path is not duplicated");
        explicit_url.base_url = origin + "/?api-version=1#local";
        check(agent::OpenAiCompatClient{explicit_url}.complete(messages) == content,
              "a root URL gets one slash, preserves its query and omits its fragment");
    } catch (const std::exception& e) {
        std::printf("[FAIL] complete() threw: %s\n", e.what());
        ++failures;
    }

    // 2. Streaming completion: deltas arrive, in order, with a finish event.
    try {
        std::string streamed;
        bool finished = false;
        std::string finish_reason;
        client.complete_stream(messages, {}, [&](const agent::StreamEvent& e) {
            streamed += e.delta;
            if (e.finish) {
                finished = true;
                finish_reason = e.finish_reason;
            }
        });
        check(streamed == "hello", "complete_stream() reassembles deltas");
        check(finished, "complete_stream() reports the finish event");
        std::vector<agent::ToolCallInfo> calls;
        client.complete_stream(messages, {}, [&](const agent::StreamEvent& e) {
            calls.insert(calls.end(), e.tool_calls.begin(), e.tool_calls.end());
        });
        check(calls.size() == 1 && calls[0].id == "case" && calls[0].name == "calculator" &&
                  calls[0].args == "{}", "null content preserves split tool-call arguments");
        check(finish_reason == "stop", "finish_reason is stop");
    } catch (const std::exception& e) {
        std::printf("[FAIL] complete_stream() threw: %s\n", e.what());
        ++failures;
    }

    {
        auto non_stream = cfg;
        non_stream.streaming = false;
        agent::OpenAiCompatClient once(non_stream);
        std::string text;
        once.complete_stream(messages, {}, [&](const agent::StreamEvent& e) { text += e.delta; });
        check(text == "hello from Mira", "streaming off sends the non-streaming request");
    }

    // 3. HTTP failures still report provider details, never user-visible deltas.
    cfg.base_url = origin + "/error";
    agent::OpenAiCompatClient error_client{cfg};
    int events = 0;
    auto count_event = [&](const agent::StreamEvent&) { ++events; };
    expect_error([&] { error_client.complete(messages); }, "LLM HTTP 429: quota exceeded",
                 "buffered error includes HTTP status and API message");
    expect_error([&] { error_client.complete_stream(messages, {}, count_event); },
                 "LLM HTTP 429: quota exceeded", "stream error includes HTTP status and API message");
    cfg.base_url = origin + "/bad-stream";
    expect_error([&] { agent::OpenAiCompatClient{cfg}.complete_stream(messages, {}, count_event); },
                 "LLM HTTP 503: data: [DONE]", "SSE-like error body remains diagnostic text");
    check(events == 0, "HTTP errors emit no stream events");

    // 4. Stop both before a buffered request and during an SSE callback.
    std::stop_source cancel;
    cfg.base_url = origin + "/cancel";
    agent::OpenAiCompatClient cancellable{cfg};
    cancellable.set_stop_token(cancel.get_token());
    expect_error([&] {
        cancellable.complete_stream(messages, {}, [&](const agent::StreamEvent& event) {
            ++events;
            if (event.delta == "first") cancel.request_stop();
        });
    }, "cancelled", "cancellation in the first callback interrupts the stream");
    check(events == 1, "cancellation suppresses subsequent events in the same slice");
    expect_error([&] { cancellable.complete(messages); }, "cancelled",
                 "a pre-cancelled buffered request stops before I/O");
    expect_error([&] {
        client.complete_stream(messages, {}, [](const agent::StreamEvent&) {
            throw std::runtime_error("callback failed");
        });
    }, "callback failed", "an SSE callback exception propagates safely");

    // 5. Even legacy verify_ssl=false must not allow fallback to plaintext.
    cfg.base_url = "https://127.0.0.1:" + std::to_string(port) + "/v1";
    cfg.timeout_sec = 2;
    cfg.verify_ssl = false;
    agent::OpenAiCompatClient secure_client{cfg};
    expect_error([&] { secure_client.complete(messages); }, "TLS handshake failed",
                 "HTTPS rejects the plaintext peer through the TLS handshake");

    std::printf(failures == 0 ? "SMOKE OK\n" : "SMOKE FAILED\n");
    return failures == 0 ? 0 : 1;
}
