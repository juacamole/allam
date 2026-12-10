#pragma once

#include "config.hpp"
#include "server.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace allam {

class Daemon {
public:
    Daemon(Config cfg, std::string socket);
    int run();

private:
    void work();
    void refresh();
    void start_server();
    void restart(std::pair<int, int> sizes, std::optional<std::string> model);
    void serve(int fd);
    nlohmann::json handle(const std::string& line);
    nlohmann::json status();
    nlohmann::json memory(bool all);
    std::optional<std::string> check_fit(int ubatch);
    void cache();
    bool save_slots(const std::string& model);
    void restore_slots(const std::string& model);

    Config cfg_;
    std::string socket_;
    Server server_;

    std::mutex mu_;
    std::condition_variable wake_;
    std::string phase_ = "starting";
    std::optional<std::string> model_;
    std::string model_state_ = "unloaded";
    int ubatch_;
    int batch_;
    bool busy_ = false;
    bool poke_ = false;
    std::optional<std::pair<int, int>> pending_;
    std::chrono::steady_clock::time_point started_ {};

    struct Measured {
        Footprint footprint;
        int ubatch;
        int batch;
    };
    std::map<std::string, Measured> measured_;
    uint64_t generation_ = 0;

    std::optional<std::string> resident_;
    std::optional<double> decodes_;
    std::atomic<bool> dirty_ {false};
    std::chrono::steady_clock::time_point active_at_ {};
    std::atomic<bool> restoring_ {false};
    std::mutex slot_mu_;
};

}
