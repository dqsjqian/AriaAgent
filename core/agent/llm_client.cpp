// AriaAgent — OpenAI-compatible LLM client (provider-agnostic).
//
// Implements the chat completions protocol shared by DeepSeek, OpenAI,
// Moonshot/Kimi, Qwen and others. The only DeepSeek-specific bit is the
// default base_url; everything else is the standard protocol.
//
// Transport: Mira's HTTP/HTTPS clients own URL parsing, DNS, dialing,
// verified TLS and HTTP framing. Each synchronous call drives its own
// EventLoop; SSE delivery happens as the response arrives.
#include "agent/llm_client.hpp"

#include <mira/client/http.hpp>
#include <mira/client/https.hpp>
#include <mira/tls/error.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <map>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

namespace agent {

using json = nlohmann::json;

// ── ctor ────────────────────────────────────────────────────────────────────
OpenAiCompatClient::OpenAiCompatClient(Config cfg) : cfg_(std::move(cfg)) {
    if (cfg_.api_key.empty()) {
        if (const char* k = std::getenv("ARIA_LLM_API_KEY"); k && *k) {
            cfg_.api_key = k;
        }
    }
    if (cfg_.api_key.empty() && cfg_.base_url.find("deepseek") != std::string::npos) {
        if (const char* k = std::getenv("DEEPSEEK_API_KEY"); k && *k) {
            cfg_.api_key = k;
        }
    }
    if (cfg_.api_key.empty() && cfg_.base_url.find("openai") != std::string::npos) {
        if (const char* k = std::getenv("OPENAI_API_KEY"); k && *k) {
            cfg_.api_key = k;
        }
    }
    if (cfg_.api_key.empty()) {
        throw std::runtime_error(
            "No LLM API key configured. Set ARIA_LLM_API_KEY (or "
            "DEEPSEEK_API_KEY / OPENAI_API_KEY for the default endpoints).");
    }
    auth_header_ = "Bearer " + cfg_.api_key;
}

namespace {

// Append the provider-specific suffix to the path, not to a query or fragment.
// Leave authority parsing (including IPv6 and ports) and Host entirely to Mira.
std::string completion_url(std::string_view base) {
    constexpr std::string_view whitespace = " \t\r\n\v\f";
    base = base.substr(0, base.find_last_not_of(whitespace) + 1);
    if (!base.empty()) base.remove_prefix(base.find_first_not_of(whitespace));
    if (!base.starts_with("http://") && !base.starts_with("https://")) {
        throw std::invalid_argument("LLM URL must start with http:// or https://");
    }
    const auto authority = base.find("://") + 3;
    const auto path = base.find_first_of("/?#", authority);
    if (authority == base.size() || path == authority) {
        throw std::invalid_argument("LLM URL is missing a host");
    }
    if (base.substr(authority, path - authority).contains('@')) {
        throw std::invalid_argument("LLM URL must not contain credentials");
    }
    auto endpoint = base.substr(0, base.find_first_of("?#"));
    const auto tail = base.substr(endpoint.size());
    while (endpoint.ends_with('/')) endpoint.remove_suffix(1);
    constexpr std::string_view suffix = "/chat/completions";
    std::string url{endpoint};
    if (path >= endpoint.size() || !endpoint.substr(path).ends_with(suffix)) url += suffix;
    url += tail;
    return url;
}

std::string http_error_detail(const std::string& body) {
    if (body.empty()) return "server returned an empty error response";
    try {
        const auto parsed = json::parse(body);
        if (parsed.contains("error")) {
            const auto& error = parsed["error"];
            if (error.is_string()) return error.get<std::string>().substr(0, 500);
            if (error.is_object() && error.contains("message") &&
                error["message"].is_string()) {
                return error["message"].get<std::string>().substr(0, 500);
            }
        }
        if (parsed.contains("message") && parsed["message"].is_string()) {
            return parsed["message"].get<std::string>().substr(0, 500);
        }
        if (parsed.contains("detail") && parsed["detail"].is_string()) {
            return parsed["detail"].get<std::string>().substr(0, 500);
        }
    } catch (const json::exception&) {
        // Fall back to the bounded plain-text response below.
    }
    std::string detail = body.substr(0, 500);
    std::replace(detail.begin(), detail.end(), '\n', ' ');
    std::replace(detail.begin(), detail.end(), '\r', ' ');
    return detail;
}

using ChunkSink = std::function<void(std::string_view)>;

std::string run_exchange(const LlmClient::Config& cfg, const std::string& auth_header,
                         const MessageList& messages, const json& tools,
                         std::stop_token stop, const ChunkSink& on_chunk = {}) {
    const auto url = completion_url(cfg.base_url);
    if (!cfg.verify_ssl) {
        std::cerr << "[llm] verify_ssl=false is ignored: the Mira transport "
                     "always verifies TLS certificates\n";
    }
    json body{{"model", cfg.model}, {"stream", static_cast<bool>(on_chunk)},
              {"messages", json::array()}};
    for (const auto& message : messages) body["messages"].push_back(message.to_json());
    if (!tools.is_null() && !tools.empty()) body["tools"] = tools;

    Mira::client::FetchRequest request{.url = url, .method = Mira::http::Method::post,
                                       .body = body.dump()};
    request.headers.append("Authorization", auth_header);
    request.headers.append("Content-Type", "application/json");
    request.headers.append("Accept", on_chunk ? "text/event-stream" : "application/json");
    request.headers.append("Connection", "close");

    // The client's default 60s ceiling must not shorten the configured LLM timeout.
    const auto timeout = std::chrono::seconds(cfg.timeout_sec > 0 ? cfg.timeout_sec : 120);
    Mira::client::Options policy;
    policy.http.request_timeout = timeout;
    const Mira::client::FetchOptions options{.timeout = timeout, .stop = stop};
    auto loop = Mira::EventLoop::create();
    if (!loop) throw std::runtime_error("EventLoop creation failed: " + loop.error().message());

    auto failure = [&](const Mira::Error& error) {
        std::string message = on_chunk ? "LLM stream failed for " : "LLM request failed for ";
        message += url.substr(0, url.find_first_of("?#")) + ": ";
        if (error == Mira::tls::Errc::protocol_error ||
            error == Mira::tls::Errc::certificate_verify_failed) {
            message += "TLS handshake failed: ";
        }
        return std::runtime_error(message + error.message());
    };

    std::string response_body;
    unsigned status = 0;
    // Keep the coroutine closure alive until run_until_complete returns.
    auto exchange = [&](auto client) -> Mira::Task<void> {
        if (!client) throw failure(client.error());
        if (!on_chunk) {
            auto response = co_await client->request(std::move(request), options);
            if (!response) throw failure(response.error());
            status = response->status;
            response_body = std::move(response->body);
            co_return;
        }
        auto consume = [&](const Mira::http::Response& head,
                           std::span<const std::byte> bytes) -> Mira::Result<void> {
            const std::string_view part{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
            if (head.status == 200) {
                on_chunk(part);
            } else {
                // An error body is never an SSE event. Retain only a bounded preview.
                response_body.append(part.substr(0, 4096 - response_body.size()));
            }
            return {};
        };
        auto response = co_await client->stream(std::move(request), consume, options);
        if (!response) throw failure(response.error());
        status = response->status;
    };

    Mira::Result<void> ran;
    if (url.starts_with("https://")) {
        auto factory = Mira::client::HttpsFactory::create();
        if (!factory) throw std::runtime_error("TLS context creation failed: " + factory.error().message());
        ran = loop->run_until_complete(exchange(
            Mira::client::HttpsClient::create(*loop, std::move(*factory), policy)));
    } else {
        ran = loop->run_until_complete(exchange(Mira::client::HttpClient::create(*loop, {}, policy)));
    }
    if (!ran) throw failure(ran.error());
    if (status != 200) {
        throw std::runtime_error("LLM HTTP " + std::to_string(status) +
                                 ": " + http_error_detail(response_body));
    }
    return response_body;
}

}  // namespace

// ── Non-streaming completion ────────────────────────────────────────────────
std::string OpenAiCompatClient::complete(const MessageList& messages,
                                         const json& tools) {
    const auto body = run_exchange(cfg_, auth_header_, messages, tools, stop_);
    return json::parse(body).at("choices").at(0).at("message").at("content").get<std::string>();
}

// ── Streaming completion (true token-by-token) ──────────────────────────────
void OpenAiCompatClient::complete_stream(
    const MessageList& messages,
    const json& tools,
    const std::function<void(const StreamEvent&)>& on_event) {
    // Accumulate raw SSE chunks; parse "data: {...}" lines as they arrive.
    // Tool-call deltas: OpenAI streams each tool_call split across chunks,
    // identified by an integer index — merge fragments by that index.
    std::string sse_buffer;
    std::map<int, ToolCallInfo> tool_acc;
    auto emit_line = [&](const std::string& line) {
        if (line.empty()) return;
        const std::string prefix = "data:";
        if (line.rfind(prefix, 0) != 0) return;
        std::string payload = line.substr(prefix.size());
        if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
        if (payload == "[DONE]") {
            StreamEvent e; e.finish = true; e.finish_reason = "stop";
            for (const auto& [idx, tc] : tool_acc) {
                (void)idx;
                e.tool_calls.push_back(tc);
            }
            tool_acc.clear();
            on_event(e);
            return;
        }
        StreamEvent e;
        try {
            json chunk = json::parse(payload);
            auto& choice = chunk["choices"][0];
            if (choice.contains("delta") && choice["delta"].contains("content") &&
                choice["delta"]["content"].is_string()) {
                e.delta = choice["delta"]["content"].get<std::string>();
            }
            if (choice.contains("finish_reason") &&
                !choice["finish_reason"].is_null()) {
                e.finish = true;
                e.finish_reason = choice["finish_reason"].get<std::string>();
            }
            if (choice.contains("delta") && choice["delta"].contains("tool_calls")) {
                for (auto& tc : choice["delta"]["tool_calls"]) {
                    int idx = tc.value("index", 0);
                    auto& acc = tool_acc[idx];
                    if (tc.contains("id") && tc["id"].is_string()) {
                        const auto id = tc["id"].get<std::string>();
                        if (!id.empty()) acc.id = id;
                    }
                    if (tc.contains("function")) {
                        auto& fn = tc["function"];
                        if (fn.contains("name") && fn["name"].is_string()) {
                            const auto name = fn["name"].get<std::string>();
                            if (!name.empty()) acc.name = name;
                        }
                        if (fn.contains("arguments")) {
                            const auto part = fn["arguments"].get<std::string>();
                            // Most providers send argument deltas, while some
                            // OpenAI-compatible gateways send the full argument
                            // snapshot on every chunk. Support both forms.
                            if (!acc.args.empty() && part.rfind(acc.args, 0) == 0) {
                                acc.args = part;
                            } else if (acc.args.rfind(part, 0) != 0) {
                                acc.args += part;
                            }
                        }
                    }
                }
            }
            if (e.finish && !tool_acc.empty()) {
                for (const auto& [idx, tc] : tool_acc) {
                    (void)idx;
                    e.tool_calls.push_back(tc);
                }
                tool_acc.clear();
            }
        } catch (const json::exception&) {
            return;  // skip malformed chunk, keep streaming
        }
        on_event(e);
    };

    const auto stop = stop_;
    ChunkSink receiver = [&](std::string_view data) {
        sse_buffer.append(data);
        size_t pos = 0;
        while (!stop.stop_requested()) {
            size_t nl = sse_buffer.find('\n', pos);
            if (nl == std::string::npos) break;
            std::string line = sse_buffer.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            emit_line(line);
            pos = nl + 1;
        }
        sse_buffer.erase(0, pos);
    };

    if (cfg_.streaming) {
        run_exchange(cfg_, auth_header_, messages, tools, stop, receiver);
    } else {
        const auto parsed = json::parse(run_exchange(cfg_, auth_header_, messages, tools, stop));
        const auto& choice = parsed.at("choices").at(0);
        const auto& message = choice.at("message");
        StreamEvent event;
        if (message.contains("content") && message.at("content").is_string())
            event.delta = message.at("content").get<std::string>();
        if (message.contains("tool_calls")) {
            for (const auto& tc : message.at("tool_calls")) {
                const auto& fn = tc.at("function");
                event.tool_calls.push_back({tc.value("id", ""), fn.at("name").get<std::string>(),
                                            fn.value("arguments", "{}")});
            }
        }
        event.finish = true;
        event.finish_reason = choice.value("finish_reason", "stop");
        on_event(event);
    }
}

// ── Factory ─────────────────────────────────────────────────────────────────
std::unique_ptr<LlmClient> create_llm_client(const LlmClient::Config& overrides) {
    LlmClient::Config cfg;
    cfg.base_url = overrides.base_url.empty()
        ? "https://api.deepseek.com" : overrides.base_url;
    cfg.model = overrides.model.empty() ? "deepseek-chat" : overrides.model;
    cfg.timeout_sec = overrides.timeout_sec;
    cfg.verify_ssl = overrides.verify_ssl;
    cfg.streaming = overrides.streaming;
    if (const char* v = std::getenv("ARIA_LLM_STREAMING"); v && *v) cfg.streaming = *v != '0';

    if (const char* v = std::getenv("ARIA_LLM_BASE_URL"); v && *v) cfg.base_url = v;
    if (const char* v = std::getenv("ARIA_LLM_MODEL"); v && *v) cfg.model = v;
    if (!overrides.api_key.empty()) cfg.api_key = overrides.api_key;

    auto client = std::make_unique<OpenAiCompatClient>(cfg);
    return client;
}

// ── Tool schema ─────────────────────────────────────────────────────────────
json build_tools_schema(const std::vector<Tool>& tools) {
    json arr = json::array();
    for (const auto& t : tools) {
        arr.push_back({
            {"type", "function"},
            {"function", {
                {"name", t.name},
                {"description", t.description},
                {"parameters", t.parameters}
            }}
        });
    }
    return arr;
}

}  // namespace agent
