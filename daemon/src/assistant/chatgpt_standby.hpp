#pragma once

#include "assistant/tls_ws_client.hpp"
#include "config.hpp"
#include "utils/json_min.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

namespace openstation {

// Один резерв на существующем потоке прогрева. У него нет доступа к PCM, памяти или инструментам.
class ChatGptStandby {
public:
    using Mint = std::function<bool(const AssistantConfig&, std::string&, std::string&,
                                    std::vector<std::string>&, std::string&, const std::atomic<bool>*, bool)>;
    using Login = std::function<uint64_t()>;
    using Clock = int64_t (*)();
    struct Lease {
        std::unique_ptr<TlsWsClient> ws;
        std::string model;
        int64_t expires_at = 0;
        uint64_t login = 0;
    };

    static bool enabled(const AssistantConfig& cfg);
    static bool changed(const AssistantConfig& a, const AssistantConfig& b);
    uint64_t revision() const { return revision_.load(); }
    void invalidate();
    void tick(uint64_t revision, const AssistantConfig& cfg, const Mint& mint, const Login& login,
              const char* ca, Clock now);
    Lease take(const AssistantConfig& cfg, uint64_t login, int64_t now_ms);
    static bool activate(TlsWsClient& ws, const std::string& update, std::string& ack,
                         const std::atomic<bool>& abort, Clock now);
    void record_ready(bool warm, int64_t elapsed_ms);
    json::Value status(const AssistantConfig& cfg, bool muted, bool active, uint64_t login) const;

private:
    bool fresh(const AssistantConfig& cfg, int64_t now_ms) const;
    bool probe(TlsWsClient& ws, int64_t now_ms);
    mutable std::mutex mu_;
    std::atomic<uint64_t> revision_{0};
    std::atomic<bool> cancel_{false};
    TlsWsClient* in_flight_ = nullptr; // Только request_abort() под mu_; сеть обслуживает один поток.
    Lease ready_;
    std::string voice_, proxy_, requested_model_;
    uint64_t login_ = 0;
    int64_t created_ms_ = 0, ping_ms_ = 0, retry_ms_ = 0;
    uint32_t previous_pongs_ = 0;
    bool waiting_pong_ = false, refresh_required_ = false;
    unsigned failures_ = 0;
    int64_t hits_ = 0, last_ready_ms_ = -1;
    bool last_warm_ = false;
};

} // namespace openstation
