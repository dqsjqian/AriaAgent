#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <nlohmann/json.hpp>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace agent {
// Serialize before touching the old document. Only publish a fully closed file
// in the same directory. For a new session, never replace an existing name.
inline bool write_json(const std::filesystem::path& path, const nlohmann::json& doc,
                       bool create_only = false) {
    namespace fs = std::filesystem;
    std::string bytes;
    try { bytes = doc.dump(2); } catch (const nlohmann::json::exception&) { return false; }
    static std::atomic<unsigned long> seq{0};
    auto tmp = path;
    tmp += ".tmp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
         + "-" + std::to_string(seq.fetch_add(1));
    std::error_code ec;
#ifdef _WIN32
    std::FILE* fp = nullptr;
    if (_wfopen_s(&fp, tmp.c_str(), L"wbx") != 0) return false;
#else
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    auto* fp = ::fdopen(fd, "wb");
    if (!fp) { ::close(fd); fs::remove(tmp, ec); return false; }
#endif
    if (!fp) return false;
    const bool written = std::fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size();
    const bool closed = std::fclose(fp) == 0;
    if (written && closed) {
        if (create_only) fs::create_hard_link(tmp, path, ec);
        else fs::rename(tmp, path, ec);
        if (!ec && !create_only) return true;
    }
    const bool ok = written && closed && !ec;
    fs::remove(tmp, ec);
    return ok;
}
} // namespace agent
