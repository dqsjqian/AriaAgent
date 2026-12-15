// AriaAgent — ChatViewModel implementation (framework-agnostic core).
#include "chat/viewmodel/chat_view_model.hpp"
#include "agent/shell_tools.hpp"
#include <aria/runtime/dispatcher.hpp>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <future>
#include <utility>

namespace {
// A session switch cancels the operation even if the user immediately switches
// back. Completion still runs on cancellation, but never after VM destruction.
struct Turn {
    std::weak_ptr<int> lifetime;
    std::stop_token stop;
    std::string session;

    template<class F> void post(F f, bool completion = false) const {
        aria::runtime::main_dispatcher()->post([turn = *this, f = std::move(f), completion]() mutable {
            if (turn.lifetime.expired() || (!completion && turn.stop.stop_requested())) return;
            f();
        });
    }
};

bool legacy_success(const std::string& result) {
    if (result.empty() || result.starts_with("error:")) return false;
    const auto parsed = nlohmann::json::parse(result, nullptr, false);
    return !parsed.contains("error");
}
} // namespace

ChatViewModel::ChatViewModel(agent::ToolRegistry& registry, agent::SessionStore& sessions,
                             agent::ToolTraceStore& trace,
                             std::shared_ptr<aria::i18n::LocaleContext> locale,
                             std::unique_ptr<agent::LlmClient> client)
    : BaseVm(std::move(locale)), registry_(registry),
      engine_(registry_, agent::AgentEngine::Config{}, std::move(client)),
      sessions_(sessions), trace_(trace) {
    busy = false;
    session_sub_ = sessions_.session_changed.connect([this] {
        stop();
        reload_messages();
    });
    reload_messages();
}

ChatViewModel::~ChatViewModel() {
    lifetime_.reset();
    stop_.request_stop();
    if (worker_ && worker_->joinable()) worker_->join();
}

void ChatViewModel::reload_model_settings() { model_settings_dirty_ = true; }

bool ChatViewModel::set_workspace(const std::string& root, int access) {
    if (running_ || compacting_) return false;
    try {
        if (root != engine_.workspace_root() || access != engine_.workspace_access()) {
            agent::stop_all_background_processes();
        }
        engine_.set_workspace(root, access);
        return true;
    } catch (const std::exception&) { return false; }
}

void ChatViewModel::reload_messages() {
    streaming_row_.reset();
    messages.clear();
    trace_.clear();
    const auto& history = sessions_.current_history();
    for (size_t i = 0; i < history.size(); ++i) {
        const auto& m = history[i];
        if (m.role == agent::Role::User) push_user(m.content);
        if (m.role != agent::Role::Assistant) continue;
        if (m.tool_calls.empty()) push_assistant(m.content);
        for (const auto& tc : m.tool_calls) {
            agent::ToolCallRecord rec;
            rec.id = tc.id;
            rec.name = tc.name;
            rec.args = tc.args;
            rec.succeeded = false;
            // Call IDs may be reused in later rounds. Only match this group.
            for (size_t j = i + 1; j < history.size() && history[j].role == agent::Role::Tool; ++j) {
                const auto& result = history[j];
                if (result.tool_call_id != tc.id) continue;
                rec.result = result.tool_result.empty() ? result.content : result.tool_result;
                rec.succeeded = result.tool_succeeded ? *result.tool_succeeded : legacy_success(rec.result);
                break;
            }
            push_tool(rec);
        }
    }
    phase_text = "";
    streaming_text = "";
}

void ChatViewModel::send(const std::string& input) {
    if (input.empty() || running_ || compacting_) return;
    // Only a completed worker can be reaped here. stop() does not join the UI.
    if (worker_ && worker_->joinable()) worker_->join();
    worker_.reset();
    if (model_settings_dirty_.exchange(false)) engine_.reload_client();
    const char* prompt = std::getenv("ARIA_LLM_SYSTEM_PROMPT");
    engine_.set_system_prompt(prompt && *prompt ? prompt : tr("default_system_prompt"));
    auto& history = sessions_.current_history();
    if (!history.empty() && history.front().role == agent::Role::System) {
        history.front().content = engine_.system_prompt();
    } else {
        history.insert(history.begin(), {agent::Role::System, engine_.system_prompt(), {}, "", "", false});
    }
    history.push_back({agent::Role::User, input, {}, "", "", false});
    if (!sessions_.persist_current()) {
        history.pop_back();
        const auto message = tr("storage_error");
        phase_text = message;
        error_occurred.emit(message);
        return;
    }
    stop_ = std::stop_source{};
    const Turn turn{lifetime_, stop_.get_token(), sessions_.current_id()};
    auto snapshot = history;
    running_ = true;
    skill_loaded_this_run_ = false;
    busy = true;
    phase_text = tr("phase_thinking");
    push_user(input);
    streaming_row_ = std::make_shared<UiMessage>(UiMessage{agent::Role::Assistant, "Agent",
                                                         tr("msg_agent"), "", false, ""});
    messages.push_back(streaming_row_);
    streaming_text = "";

    // The worker never accesses the mutable SessionStore or UI collections.
    worker_ = std::make_unique<std::thread>([this, turn, log = std::move(snapshot)]() mutable {
        agent::AgentCallbacks cb;
        cb.stop = turn.stop;
        cb.on_text_delta = [this, turn](const std::string& delta) {
            turn.post([this, delta] {
                if (!streaming_row_) return;
                streaming_text = streaming_text.get() + delta;
                streaming_row_->text = streaming_text.get();
                messages.replace_at(messages.size() - 1, streaming_row_);
            });
        };
        cb.on_tool_call = [this, turn](const agent::ToolCallRecord& rec) {
            if (rec.name == "use_skill" && rec.succeeded) skill_loaded_this_run_ = true;
            turn.post([this, rec] {
                phase_text = tr("phase_tooling") + " (" + rec.name + ")";
                if (streaming_row_) messages.remove_at(messages.size() - 1);
                streaming_text = "";
                push_tool(rec);
                streaming_row_ = std::make_shared<UiMessage>(UiMessage{agent::Role::Assistant, "Agent",
                                                                     tr("msg_agent"), "", false, ""});
                messages.push_back(streaming_row_);
            });
        };
        cb.on_phase = [this, turn](agent::AgentPhase phase) {
            turn.post([this, phase] {
                switch (phase) {
                    case agent::AgentPhase::Thinking: phase_text = tr("phase_thinking"); break;
                    case agent::AgentPhase::Tooling: phase_text = tr("phase_tooling"); break;
                    default: phase_text = ""; break;
                }
            });
        };
        cb.on_approval = [this, turn](const std::string& tool, const std::string& args) {
            if (turn.stop.stop_requested()) return false;
            if (!skill_loaded_this_run_) {
                if (const char* mode = std::getenv("ARIA_WORKSPACE_WRITE"); mode && *mode == '2') return true;
            }
            auto answer = std::make_shared<std::promise<bool>>();
            auto future = answer->get_future();
            turn.post([this, tool, args, answer] {
                bool allowed = false;
                try { if (approval_ui) allowed = approval_ui(tool, args); }
                catch (...) { /* an unavailable approval UI must fail closed */ }
                answer->set_value(allowed);
            });
            // The UI may already be shutting down and no longer pumping posts.
            while (!turn.stop.stop_requested()) {
                if (future.wait_for(std::chrono::milliseconds(20)) == std::future_status::ready)
                    return future.get() && !turn.stop.stop_requested();
            }
            return false;
        };
        std::string error;
        // run() throws after reporting engine errors. Use one terminal path.
        try { engine_.run(log, cb); }
        catch (const std::exception& ex) { error = ex.what(); }
        turn.post([this, turn, log = std::move(log), error = std::move(error)]() mutable {
            if (turn.stop.stop_requested() || sessions_.current_id() != turn.session) {
                finish_cancelled();
                return;
            }
            sessions_.current_history() = std::move(log);
            if (!sessions_.persist_current()) error = tr("storage_error");
            if (!error.empty()) {
                finalize_error(error);
                error_occurred.emit(error);
                return;
            }
            finalize_success();
            finished.emit();
        }, true);
    });
}

void ChatViewModel::stop() {
    if (running_ || compacting_) stop_.request_stop();
}

void ChatViewModel::finish_cancelled() {
    running_ = false;
    compacting_ = false;
    reload_messages();
    busy = false;
}

void ChatViewModel::finalize_success() {
    if (streaming_row_) {
        streaming_row_->text = streaming_text.get();
        messages.replace_at(messages.size() - 1, streaming_row_);
        streaming_row_.reset();
    }
    running_ = false;
    phase_text = "";
    streaming_text = "";
    maybe_compact();
    if (!compacting_) busy = false;
}

void ChatViewModel::finalize_error(const std::string& err) {
    if (streaming_row_) {
        streaming_row_->text = tr("msg_error_prefix") + err;
        messages.replace_at(messages.size() - 1, streaming_row_);
        streaming_row_.reset();
    } else {
        push_assistant(tr("msg_error_prefix") + err);
    }
    running_ = false;
    phase_text = tr("phase_error");
    streaming_text = "";
    busy = false;
}

void ChatViewModel::maybe_compact() {
    constexpr size_t kThreshold = 32, kKeepTail = 8;
    const auto& history = sessions_.current_history();
    if (history.size() < kThreshold) return;
    size_t cut = history.size() - kKeepTail;
    while (cut > 1 && history[cut].role == agent::Role::Tool) --cut;
    if (cut <= 1) return;
    agent::MessageList prefix(history.begin(), history.begin() + static_cast<std::ptrdiff_t>(cut));
    if (worker_ && worker_->joinable()) worker_->join();
    stop_ = std::stop_source{};
    const Turn turn{lifetime_, stop_.get_token(), sessions_.current_id()};
    compacting_ = true;
    phase_text = tr("phase_compacting");
    worker_ = std::make_unique<std::thread>([this, turn, prefix = std::move(prefix), cut] {
        std::string summary;
        try { summary = engine_.summarize(prefix, turn.stop); }
        catch (const std::exception&) { /* keep the original history */ }
        turn.post([this, turn, cut, summary] {
            if (turn.stop.stop_requested() || sessions_.current_id() != turn.session) {
                finish_cancelled();
                return;
            }
            auto& current = sessions_.current_history();
            phase_text = "";
            if (!summary.empty() && current.size() >= cut) {
                agent::MessageList compacted{current.front()};
                compacted.push_back({agent::Role::System, tr("msg_compacted") + summary, {}, "", "", false});
                compacted.insert(compacted.end(), current.begin() + static_cast<std::ptrdiff_t>(cut), current.end());
                current.swap(compacted);
                if (sessions_.persist_current()) reload_messages();
                else {
                    current.swap(compacted);
                    error_occurred.emit(tr("storage_error"));
                }
            }
            compacting_ = false;
            busy = false;
        }, true);
    });
}

void ChatViewModel::push_user(const std::string& text) {
    messages.push_back(std::make_shared<UiMessage>(UiMessage{agent::Role::User, "You", tr("msg_user"),
                                                            text, false, ""}));
}

void ChatViewModel::push_assistant(const std::string& text) {
    messages.push_back(std::make_shared<UiMessage>(UiMessage{agent::Role::Assistant, "Agent", tr("msg_agent"),
                                                            text, false, ""}));
}

void ChatViewModel::push_tool(const agent::ToolCallRecord& rec) {
    trace_.add(rec);
    messages.push_back(std::make_shared<UiMessage>(UiMessage{agent::Role::Tool, "Tool",
        tr("msg_tool_prefix") + rec.name, rec.args + "  →  " + rec.result, true, rec.name}));
}
