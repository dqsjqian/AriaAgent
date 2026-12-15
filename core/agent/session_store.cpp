// AriaAgent — session store implementation.
#include "agent/session_store.hpp"
#include "agent/atomic_json.hpp"
#include "i18n/AppLocale.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <utility>

using json = nlohmann::json;
namespace fs = std::filesystem;
namespace {
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string home_dir() {
    const char* h = std::getenv("USERPROFILE");
    if (!h || !*h) h = std::getenv("HOME");
    return h ? h : ".";
}

struct StoredSession {
    agent::MessageList messages;
    int64_t created_at;
};

// Never use the public empty-on-missing result as a writable snapshot.
std::optional<StoredSession> read_session(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    try {
        const auto doc = json::parse(f);
        if (!doc.is_object() || !doc.contains("messages") || !doc.at("messages").is_array() ||
            doc.value("id", path.stem().string()) != path.stem().string()) return {};
        StoredSession session{{}, doc.value("created_at", now_ms())};
        for (const auto& entry : doc.at("messages")) {
            if (!entry.is_object() || !entry.contains("role") ||
                (entry.contains("tool_calls") && !entry.at("tool_calls").is_array())) return {};
            session.messages.push_back(agent::ChatMessage::from_storage_json(entry));
        }
        return session;
    } catch (const json::exception&) { return {}; }
}
} // namespace

namespace agent {
SessionStore::SessionStore(std::shared_ptr<aria::i18n::LocaleContext> locale,
                           std::string directory)
    : locale_(std::move(locale)), directory_(directory.empty() ? base_dir() : std::move(directory)) {
    if (!locale_) throw std::invalid_argument("SessionStore requires a locale context");
    for (const auto& entry : list()) if (switch_session(entry.id)) return;
    create_session();
}

std::string SessionStore::base_dir() { return home_dir() + "/.ariaagent/sessions"; }

std::string SessionStore::path_for(const std::string& id) const {
    if (id.empty() || id.find_first_of("/\\:") != std::string::npos ||
        id.find('\0') != std::string::npos) return {};
    return directory_ + "/" + id + ".json";
}

std::string SessionStore::create(const std::string& title) {
    static std::atomic<int64_t> counter{0};
    const int64_t t = now_ms();
    std::error_code ec;
    fs::create_directories(directory_, ec);
    if (ec) return {};
    const std::string id = "s" + std::to_string(t) + "_" + std::to_string(counter.fetch_add(1));
    const json doc = {{"id", id}, {"created_at", t}, {"updated_at", t},
                      {"title", title.empty() ? locale_->tr(kTextDomain, "new_chat_default") : title},
                      {"messages", json::array()}};
    return write_json(path_for(id), doc, true) ? id : std::string{};
}

std::vector<SessionMeta> SessionStore::list() const {
    std::vector<SessionMeta> out;
    std::error_code ec;
    if (!fs::is_directory(directory_, ec)) return out;
    for (const auto& e : fs::directory_iterator(directory_, ec)) {
        if (e.path().extension() != ".json" || !e.is_regular_file(ec)) continue;
        std::ifstream f(e.path());
        if (!f.is_open()) continue;
        try {
            const auto doc = json::parse(f);
            SessionMeta m;
            m.id = doc.value("id", e.path().stem().string());
            if (m.id != e.path().stem().string() || path_for(m.id).empty()) continue;
            m.title = doc.value("title", locale_->tr(kTextDomain, "new_chat_default"));
            m.created_at = doc.value("created_at", static_cast<int64_t>(0));
            m.updated_at = doc.value("updated_at", static_cast<int64_t>(0));
            out.push_back(std::move(m));
        } catch (const json::exception&) { continue; }
    }
    std::sort(out.begin(), out.end(), [](const SessionMeta& a, const SessionMeta& b) {
        return a.created_at > b.created_at;
    });
    return out;
}

MessageList SessionStore::load(const std::string& id) const {
    auto session = read_session(path_for(id));
    return session ? std::move(session->messages) : MessageList{};
}

void SessionStore::remove(const std::string& id) {
    std::error_code ec;
    fs::remove(path_for(id), ec);
}

bool SessionStore::create_session() {
    if (!current_id_.empty() && !persist_current()) return false;
    auto id = create();
    if (id.empty()) return false;
    current_id_ = std::move(id);
    current_history_.clear();
    session_changed.emit();
    return true;
}

bool SessionStore::switch_session(const std::string& id) {
    if (id.empty()) return false;
    if (id == current_id_) return true;
    auto incoming = read_session(path_for(id));
    if (!incoming || (!current_id_.empty() && !persist_current())) return false;
    current_id_ = id;
    current_history_ = std::move(incoming->messages);
    session_changed.emit();
    return true;
}

bool SessionStore::delete_session(const std::string& id) {
    std::error_code ec;
    if (!fs::remove(path_for(id), ec)) return false;
    if (id == current_id_) {
        current_id_.clear();
        current_history_.clear();
        for (const auto& entry : list()) if (switch_session(entry.id)) return true;
        if (create_session()) return true;
        session_changed.emit();
        return false;
    }
    session_changed.emit();
    return true;
}

bool SessionStore::persist_current(const std::string& title_hint) {
    if (current_id_.empty()) return false;
    const auto path = path_for(current_id_);
    const auto old = read_session(path);
    if (!old) return false;
    const auto title = title_hint.empty() ? derive_title() : title_hint;
    json doc = {{"id", current_id_}, {"created_at", old->created_at}, {"updated_at", now_ms()},
                {"title", title.empty() ? locale_->tr(kTextDomain, "new_chat_default") : title},
                {"messages", json::array()}};
    for (const auto& m : current_history_) doc["messages"].push_back(m.to_storage_json());
    return write_json(path, doc);
}

std::string SessionStore::derive_title() const {
    for (const auto& m : current_history_) {
        if (m.role != Role::User || m.content.empty()) continue;
        if (m.content.size() <= 24) return m.content;
        std::size_t end = 24;
        while (end && (static_cast<unsigned char>(m.content[end]) & 0xc0u) == 0x80u) --end;
        return m.content.substr(0, end) + "…";
    }
    return {};
}
} // namespace agent
