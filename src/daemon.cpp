#include "daemon.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace allam {

using nlohmann::json;

namespace {

std::atomic<bool> quit{false};

void on_signal(int) { quit = true; }

void install_signals() {
    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

sockaddr_un address(const std::string& path) {
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) throw std::runtime_error("socket path too long");
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    return addr;
}

int listen_on(const std::string& path) {
    auto addr = address(path);

    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bool taken = connect(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    close(probe);
    if (taken) throw std::runtime_error("already running on " + path);
    unlink(path.c_str());

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("socket failed");
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        throw std::runtime_error("cannot listen on " + path + ": " + std::strerror(errno));
    }
    return fd;
}

struct Active {
    std::string id;
    std::string state;
};

std::optional<Active> active(const json& models) {
    for (auto& m : models) {
        auto s = m["status"].value("value", "");
        if (s == "loaded" || s == "loading" || s == "sleeping") return Active{m.value("id", ""), s};
    }
    return std::nullopt;
}

int to_size(const std::string& s) {
    try {
        size_t n = 0;
        int v = std::stoi(s, &n);
        if (n == s.size() && v >= 0 && v <= 65536) return v;
    } catch (const std::exception&) {
    }
    return -1;
}

std::optional<std::string> pick(const std::vector<std::string>& ids, const std::string& query,
                                bool (*match)(const std::string&, const std::string&), std::string& err) {
    std::vector<std::string> hits;
    for (auto& id : ids) {
        if (match(id, query)) hits.push_back(id);
    }
    if (hits.size() == 1) return hits[0];
    if (hits.size() > 1) {
        err = "ambiguous model " + query + ":";
        for (auto& h : hits) err += " " + h;
    }
    return std::nullopt;
}

std::optional<std::string> resolve(const json& models, const std::string& query, std::string& err) {
    std::vector<std::string> ids;
    for (auto& m : models) ids.push_back(m.value("id", ""));

    for (auto& id : ids) {
        if (id == query) return id;
    }
    if (query.find_first_not_of("0123456789") == std::string::npos) {
        int i = to_size(query);
        if (i >= 1 && i <= static_cast<int>(ids.size())) return ids[i - 1];
        err = "no model #" + query;
        return std::nullopt;
    }

    auto prefix = [](const std::string& id, const std::string& q) { return id.rfind(q, 0) == 0; };
    auto inside = [](const std::string& id, const std::string& q) { return id.find(q) != std::string::npos; };
    if (auto id = pick(ids, query, prefix, err)) return id;
    if (!err.empty()) return std::nullopt;
    if (auto id = pick(ids, query, inside, err)) return id;
    if (err.empty()) err = "no model matches " + query;
    return std::nullopt;
}

json error(const std::string& msg) {
    return {{"ok", false}, {"error", msg}};
}

std::string slot_file(const std::string& model, int slot) {
    return model + "." + std::to_string(slot) + ".bin";
}

std::optional<int> slot_of(const std::string& file, const std::string& model) {
    auto prefix = model + ".";
    if (file.size() <= prefix.size() + 4 || file.rfind(prefix, 0) != 0 || !file.ends_with(".bin")) return std::nullopt;
    int slot = to_size(file.substr(prefix.size(), file.size() - prefix.size() - 4));
    if (slot < 0) return std::nullopt;
    return slot;
}

}

Daemon::Daemon(Config cfg, std::string socket)
    : cfg_(cfg), socket_(std::move(socket)), server_(cfg), ubatch_(cfg.ubatch), batch_(cfg.batch) {}

int Daemon::run() {
    install_signals();
    int fd = listen_on(socket_);
    std::thread worker([this] { work(); });

    while (!quit) {
        pollfd p {fd, POLLIN, 0};
        if (poll(&p, 1, 500) <= 0) continue;
        int client = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) continue;
        serve(client);
        close(client);
    }

    wake_.notify_all();
    worker.join();
    close(fd);
    unlink(socket_.c_str());
    return 0;
}

void Daemon::serve(int fd) {
    timeval timeout {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    std::string line;
    char buf[512];
    while (line.find('\n') == std::string::npos && line.size() < 4096) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        line.append(buf, n);
    }
    line = line.substr(0, line.find('\n'));

    auto reply = handle(line).dump() + "\n";
    ssize_t ignored = write(fd, reply.data(), reply.size());
    (void)ignored;
}

json Daemon::handle(const std::string& line) {
    std::istringstream in(line);
    std::vector<std::string> words;
    for (std::string w; in >> w;) words.push_back(w);
    if (words.empty()) return error("empty command");

    const auto& cmd = words[0];
    if (cmd == "status") {
        auto out = status();
        out.update(memory(false));
        return out;
    }
    if (cmd == "mem") {
        auto out = memory(true);
        auto s = status();
        out["ok"] = true;
        for (auto key : {"model", "model_state", "ubatch", "batch"}) out[key] = s[key];
        return out;
    }
    if (cmd == "models" || cmd == "ls" || cmd == "list") {
        json list = json::array();
        for (auto& m : server_.models()) {
            list.push_back({{"index", list.size() + 1}, {"id", m.value("id", "")}, {"status", m["status"].value("value", "")}});
        }
        return {{"ok", true}, {"models", list}};
    }
    if (cmd == "load" || cmd == "unload") {
        std::optional<std::string> model;
        {
            std::lock_guard lock(mu_);
            if (phase_ != "running") return error("server is " + phase_);
            model = model_;
        }
        if (words.size() > 1) {
            std::string err;
            model = resolve(server_.models(), words[1], err);
            if (!model) return error(err);
        }
        else if (cmd == "load") return error("usage: load <model>");
        if (!model) return error("no model loaded");

        if (cmd == "unload" && !cfg_.slot_cache.empty()) {
            bool busy;
            {
                std::lock_guard lock(mu_);
                busy = busy_;
            }
            if (!busy) save_slots(*model);
        }
        auto err = cmd == "load" ? server_.load(*model) : server_.unload(*model);
        if (err) return error(*err);
        {
            std::lock_guard lock(mu_);
            poke_ = true;
        }
        wake_.notify_all();
        return {{"ok", true}};
    }
    if (cmd == "batch") {
        bool force = words.size() > 2 && words.back() == "force";
        if (force) words.pop_back();
        if (words.size() < 2 || words.size() > 3) return error("usage: batch <ubatch> [batch] [force]");
        int ub = to_size(words[1]);
        int b = words.size() > 2 ? to_size(words[2]) : 0;
        if (ub < 1 || b < 0) return error("batch sizes must be 1-65536");
        if (!force) {
            if (auto err = check_fit(ub)) return error(*err);
        }
        {
            std::lock_guard lock(mu_);
            if (b == 0) b = std::max(ub, batch_);
            if (ub > b) return error("ubatch must not exceed batch");
            if (ub == ubatch_ && b == batch_) pending_.reset();
            else pending_ = {ub, b};
            poke_ = true;
        }
        wake_.notify_all();
        return status();
    }
    if (cmd == "stop") {
        quit = true;
        return {{"ok", true}};
    }
    return error("unknown command " + cmd);
}

json Daemon::status() {
    std::lock_guard lock(mu_);
    return {
        {"ok", true},
        {"phase", phase_},
        {"model", model_ ? json(*model_) : json(nullptr)},
        {"model_state", model_state_},
        {"ubatch", ubatch_},
        {"batch", batch_},
        {"busy", busy_},
        {"pending", pending_ ? json{{"ubatch", pending_->first}, {"batch", pending_->second}} : json(nullptr)},
    };
}

json Daemon::memory(bool all) {
    std::optional<std::string> model;
    std::optional<Measured> current;
    json known = json::object();
    {
        std::lock_guard lock(mu_);
        if (model_ && model_state_ == "loaded") {
            model = model_;
            if (auto it = measured_.find(*model_); it != measured_.end()) current = it->second;
        }
        for (auto& [id, m] : measured_) {
            auto j = m.footprint.to_json();
            j["ubatch"] = m.ubatch;
            j["batch"] = m.batch;
            known[id] = j;
        }
    }

    json out = {
        {"memory", model && known.contains(*model) ? known[*model] : json(nullptr)},
        {"kv_in_use", nullptr},
        {"slots", nullptr},
        {"system", system_memory().to_json()},
    };
    if (all) out["known"] = known;
    if (!model) return out;

    auto slots = server_.slots(*model);
    out["slots"] = slots;
    if (current && current->footprint.pool_tokens() > 0) {
        long used = 0;
        for (auto& s : slots) used += s.value("tokens", 0L);
        long pool = current->footprint.pool_tokens();
        double share = std::min(1.0, static_cast<double>(used) / pool);
        out["kv_in_use"] = {
            {"tokens", used},
            {"capacity", pool},
            {"mib", std::round(current->footprint.kv() * share * 100) / 100},
        };
    }
    return out;
}

std::optional<std::string> Daemon::check_fit(int ubatch) {
    std::lock_guard lock(mu_);
    if (!model_ || (model_state_ != "loaded" && model_state_ != "loading")) return std::nullopt;
    auto it = measured_.find(*model_);
    if (it == measured_.end() || it->second.ubatch == ubatch || it->second.ubatch <= 0) return std::nullopt;

    double now = it->second.footprint.compute();
    double extra = now * ubatch / it->second.ubatch - now;
    long available = system_memory().available_mib;
    if (extra <= available - 1024) return std::nullopt;
    return "ubatch " + std::to_string(ubatch) + " needs ~" + std::to_string(std::lround(extra)) +
           " MiB more compute buffers, " + std::to_string(available) +
           " MiB available; add force to apply anyway";
}

void Daemon::refresh() {
    bool healthy = server_.healthy();
    auto models = healthy ? server_.models() : json::array();
    auto found = active(models);
    bool busy = healthy && server_.busy(models);
    auto footprint = server_.footprint();

    std::lock_guard lock(mu_);
    if (healthy && phase_ == "starting") phase_ = "running";
    model_ = found ? std::optional(found->id) : std::nullopt;
    model_state_ = found ? found->state : "unloaded";
    busy_ = busy;
    if (found && found->state == "loaded" && footprint.complete && footprint.generation != generation_) {
        measured_[found->id] = {footprint, ubatch_, batch_};
        generation_ = footprint.generation;
    }
}

void Daemon::start_server() {
    try {
        started_ = std::chrono::steady_clock::now();
        server_.start();
    } catch (const std::exception& e) {
        std::cerr << "allam: " << e.what() << "\n";
    }
}

bool Daemon::save_slots(const std::string& model) {
    namespace fs = std::filesystem;
    if (restoring_) return false;
    std::lock_guard lock(slot_mu_);
    bool ok = true;
    for (auto& s : server_.slots(model)) {
        int id = s.value("id", 0);
        auto file = slot_file(model, id);
        auto part = file + ".part";
        auto dir = fs::path(cfg_.slot_cache);
        std::error_code ec;
        if (s.value("tokens", 0L) == 0) {
            fs::remove(dir / file, ec);
            continue;
        }
        if (auto err = server_.save_slot(model, id, part)) {
            std::cerr << "allam: save " << file << ": " << *err << "\n";
            fs::remove(dir / part, ec);
            ok = false;
            continue;
        }
        fs::rename(dir / part, dir / file, ec);
        if (ec) {
            std::cerr << "allam: save " << file << ": " << ec.message() << "\n";
            ok = false;
            continue;
        }
        std::cerr << "allam: saved " << file << " (" << s.value("tokens", 0L) << " tokens)\n";
    }
    if (ok) dirty_ = false;
    return ok;
}

void Daemon::restore_slots(const std::string& model) {
    if (restoring_.exchange(true)) return;
    std::thread([this, model] {
        namespace fs = std::filesystem;
        std::vector<std::pair<fs::path, int>> found;
        std::error_code ec;
        for (auto& entry : fs::directory_iterator(cfg_.slot_cache, ec)) {
            if (auto slot = slot_of(entry.path().filename().string(), model)) found.emplace_back(entry.path(), *slot);
        }
        json live = json::array();
        auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(15);
        while (!found.empty() && !quit && std::chrono::steady_clock::now() < deadline) {
            live = server_.slots(model);
            if (!live.empty()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        std::lock_guard lock(slot_mu_);
        if (!found.empty()) live = server_.slots(model);
        for (auto& [path, slot] : found) {
            auto file = path.filename().string();
            bool empty = false;
            for (auto& s : live) {
                if (s.value("id", -1) == slot) empty = !s.value("processing", true) && s.value("tokens", 1L) == 0;
            }
            if (!empty) {
                if (live.empty()) continue;
                std::cerr << "allam: dropped " << file << ", slot already in use\n";
            } else if (auto err = server_.restore_slot(model, slot, file)) {
                std::cerr << "allam: restore " << file << ": " << *err << "\n";
                if (!server_.healthy()) continue;
            } else {
                std::cerr << "allam: restored " << file << "\n";
            }
            fs::remove(path, ec);
        }
        restoring_ = false;
    }).detach();
}

void Daemon::cache() {
    using std::chrono::seconds;
    bool caching = !cfg_.slot_cache.empty();
    if (!caching && cfg_.idle_unload == 0) return;

    std::optional<std::string> model;
    std::string state;
    bool busy;
    {
        std::lock_guard lock(mu_);
        model = model_;
        state = model_state_;
        busy = busy_;
    }
    auto now = std::chrono::steady_clock::now();

    if (!model || state == "unloaded") {
        resident_.reset();
        decodes_.reset();
        dirty_ = false;
        return;
    }
    if (resident_ != model) {
        resident_ = model;
        decodes_.reset();
        dirty_ = false;
        active_at_ = now;
        if (caching && state != "sleeping") restore_slots(*model);
    }
    if (state != "loaded") return;

    if (auto d = server_.decodes(*model)) {
        if (decodes_ && *d != *decodes_) busy = true;
        decodes_ = d;
    }
    if (busy) {
        dirty_ = true;
        active_at_ = now;
        return;
    }
    if (restoring_) return;

    auto idle = now - active_at_;
    if (cfg_.idle_unload > 0 && idle >= seconds(cfg_.idle_unload)) {
        active_at_ = now;
        if (caching && !save_slots(*model)) return;
        if (auto err = server_.unload(*model)) std::cerr << "allam: idle unload " << *model << ": " << *err << "\n";
        else resident_.reset();
        return;
    }
    if (caching && dirty_ && idle >= seconds(cfg_.slot_save_idle) && !save_slots(*model)) active_at_ = now;
}

void Daemon::restart(std::pair<int, int> sizes, std::optional<std::string> model) {
    if (model && !cfg_.slot_cache.empty()) save_slots(*model);
    resident_.reset();
    while (!server_.stop()) std::cerr << "allam: llama-server still busy, waiting\n";
    server_.set_batch(sizes.first, sizes.second);
    start_server();
    {
        std::lock_guard lock(mu_);
        ubatch_ = sizes.first;
        batch_ = sizes.second;
        if (pending_ == sizes) pending_.reset();
        phase_ = "starting";
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!quit && server_.alive() && !server_.healthy() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (model && !quit) {
        if (auto err = server_.load(*model)) std::cerr << "allam: reload " << *model << ": " << *err << "\n";
    }
    refresh();
}

void Daemon::work() {
    while (!quit) {
        if (!server_.alive() && std::chrono::steady_clock::now() - started_ > std::chrono::seconds(5)) {
            {
                std::lock_guard lock(mu_);
                if (phase_ == "running") std::cerr << "allam: llama-server exited, restarting\n";
                phase_ = "starting";
            }
            start_server();
        }

        refresh();

        std::optional<std::pair<int, int>> sizes;
        std::optional<std::string> model;
        {
            std::lock_guard lock(mu_);
            if (pending_ && phase_ == "running" && !busy_) {
                sizes = pending_;
                if (model_state_ == "loaded" || model_state_ == "loading") model = model_;
                phase_ = "restarting";
            }
        }
        if (sizes) restart(*sizes, model);
        else cache();

        std::unique_lock lock(mu_);
        wake_.wait_for(lock, std::chrono::seconds(1), [this] { return quit || poke_; });
        poke_ = false;
    }

    std::optional<std::string> last;
    {
        std::lock_guard lock(mu_);
        phase_ = "stopping";
        if (model_state_ == "loaded" && !busy_) last = model_;
    }
    if (last && !cfg_.slot_cache.empty()) save_slots(*last);
    while (!server_.stop()) std::cerr << "allam: llama-server still busy, waiting\n";
}

}
