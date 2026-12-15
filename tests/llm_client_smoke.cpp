// AriaAgent — functional smoke test for the Mira-backed LLM client.
//
// Spins up a real Mira HTTP server on 127.0.0.1 (port 0), points
// OpenAiCompatClient at it, and drives one non-streaming completion and one
// streaming completion through the full stack: URL parsing, request
// encoding, response reading, and SSE parsing. HTTPS against this plaintext
// peer must fail without fallback; trusted TLS exchanges are covered by Mira.
#include "agent/llm_client.hpp"
#include "agent/model.hpp"

#include <mira/core/event_loop.hpp>
#include <mira/core/task.hpp>
#include <mira/core/task_scope.hpp>
#include <mira/http/connection.hpp>
#include <mira/http/message.hpp>
#include <mira/transport/tcp.hpp>

#include <cstdio>
#include <cstring>
#include <future>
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
        auto handler = [](const Mira::http::Request& request,
                          Mira::http::ResponseWriter<Socket>& writer,
                          std::span<const std::byte> body) -> Task<Result<void>> {
            const bool wants_stream =
                body_text(body).find("\"stream\":true") != std::string_view::npos;
            (void)request;
            Mira::http::Response response;
            response.status = 200;
            if (!wants_stream) {
                const std::string payload =
                    R"({"choices":[{"message":{"content":"hello from Mira"}}]})";
                response.headers.append("Content-Type", "application/json");
                co_return co_await writer.send(response,
                    std::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(payload.data()),
                        payload.size()));
            }
            response.headers.append("Content-Type", "text/event-stream");
            co_await writer.send_head_chunked(response);
            const char* frames[] = {
                "data: {\"choices\":[{\"delta\":{\"content\":\"hel\"}}]}\n\n",
                "data: {\"choices\":[{\"delta\":{\"content\":\"lo\"}}]}\n\n",
                R"(data: {"choices":[{"delta":{"content":null,"tool_calls":[{"index":0,"id":"case","function":{"name":"calculator","arguments":"{}"}}]}}]})" "\n\n",
                "data: [DONE]\n\n",
            };
            for (const char* frame : frames) {
                co_await writer.write(std::span<const std::byte>(
                    reinterpret_cast<const std::byte*>(frame),
                    std::strlen(frame)));
            }
            co_return co_await writer.finish();
        };
        co_await Mira::http::serve_connection(socket, handler);
    }

    [[nodiscard]] std::uint16_t wait_port() {
        return port_promise.get_future().get();
    }

    void shutdown() {
        stop.request_stop();
        if (thread.joinable()) thread.join();
    }
};

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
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
    cfg.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
    cfg.api_key = "test-key";
    cfg.model = "mock-model";
    agent::OpenAiCompatClient client{cfg};

    agent::MessageList messages;
    messages.push_back(agent::ChatMessage{agent::Role::User, "hi", {}});

    // 1. Non-streaming completion.
    try {
        const std::string content = client.complete(messages);
        check(content == "hello from Mira",
              "complete() returns the mock assistant content");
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
        std::size_t calls = 0;
        client.complete_stream(messages, {}, [&](const agent::StreamEvent& e) {
            calls += e.tool_calls.size();
        });
        check(calls == 1, "null content keeps the tool call in the same delta");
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

    // 3. Exercise Mira 1.x's loop-bound TLS stream and reject a non-TLS peer.
    cfg.base_url = "https://127.0.0.1:" + std::to_string(port) + "/v1";
    cfg.timeout_sec = 2;
    try {
        agent::OpenAiCompatClient secure_client{cfg};
        (void)secure_client.complete(messages);
        check(false, "HTTPS must not fall back to the plaintext endpoint");
    } catch (const std::exception& error) {
        check(std::string_view(error.what()).find("TLS handshake failed") != std::string_view::npos,
              "HTTPS rejects the plaintext peer through the TLS handshake");
    }

    server.shutdown();
    std::printf(failures == 0 ? "SMOKE OK\n" : "SMOKE FAILED\n");
    return failures == 0 ? 0 : 1;
}
