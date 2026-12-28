#include "assistant/chatgpt_standby.hpp"
#include "assistant/openai_realtime.hpp"

#include <algorithm>
#include <ctime>

namespace openstation {
namespace {

// До активации принимаем только служебные события. Не передаём неожиданные кадры диспетчеру команд.
bool wait_event(TlsWsClient& ws, const char* expected, std::string& raw, int64_t& expires_at,
                const std::atomic<bool>& cancel, ChatGptStandby::Clock now, int64_t deadline) {
    while (!cancel.load() && now() < deadline) {
        WsFrame frame;
        std::string err;
        const auto result = ws.recv_frame(frame, 50, err);
        if (result == WsRecvStatus::Timeout) continue;
        json::Value msg;
        if (result != WsRecvStatus::Frame || frame.opcode != 1 ||
            !json::Parser::parse(frame.payload, msg) || !msg.get("type")) return false;
        const auto type = msg.get("type")->as_str();
        if (type == "conversation.created" || type == "rate_limits.updated") continue;
        if (type != expected || cancel.load()) return false;
        const auto* session = msg.get("session");
        if (session && session->get("expires_at") && session->get("expires_at")->is_num())
            expires_at = session->get("expires_at")->as_i64();
        raw = std::move(frame.payload);
        return true;
    }
    return false;
}

// Даже при наличии ключа API используем исключительно временный ключ OAuth и маршрут его выдачи.
bool prepare(ChatGptStandby::Lease& lease, const AssistantConfig& cfg, const ChatGptStandby::Mint& mint,
             const char* ca, const std::atomic<bool>& cancel, ChatGptStandby::Clock now, std::string& err) {
    std::string key;
    std::vector<std::string> hosts;
    if (!mint(cfg, key, lease.model, hosts, err, &cancel, true) || key.empty() || cancel.load()) return false;
    AssistantConfig path_cfg;
    path_cfg.openai_model = lease.model.empty() ? cfg.openai_oauth_realtime_model : lease.model;
    auto& ws = *lease.ws;
    if (!ws.connect(openai_rt::kHost, openai_rt::kPort, openai_rt::ws_path(path_cfg), ca, err, 8000,
                    hosts.empty() ? "" : hosts.front(), false, {{"Authorization", "Bearer " + key}},
                    nullptr, false, &cancel)) return false;
    const auto deadline = now() + 10000;
    std::string raw;
    if (!wait_event(ws, "session.created", raw, lease.expires_at, cancel, now, deadline)) return false;
    openai_rt::SessionParams idle;
    idle.voice = cfg.openai_oauth_voice;
    idle.announcement = true; // Пустые инструкции, tools: [], tool_choice: none.
    idle.transcription = false;
    idle.event_id_prefix = "standby";
    return !cancel.load() && ws.send_text(openai_rt::Session(idle).session_update(lease.expires_at)) &&
           wait_event(ws, "session.updated", raw, lease.expires_at, cancel, now, deadline);
}
} // namespace

// API-ключ и отдельный протокол GPT-Live не участвуют даже при сохранённой настройке резерва.
bool ChatGptStandby::enabled(const AssistantConfig& cfg) {
    return cfg.openai_oauth_standby && cfg.mode == "gemini" && cfg.routing == "chatgpt_oauth" &&
           cfg.openai_oauth_realtime_model != "gpt-live-1.2";
}

// Остальные параметры, включая плагины и персонализацию, применяются только при активации.
bool ChatGptStandby::changed(const AssistantConfig& a, const AssistantConfig& b) {
    return enabled(a) != enabled(b) || a.enabled != b.enabled || a.wake_word_enabled != b.wake_word_enabled ||
           a.openai_oauth_proxy != b.openai_oauth_proxy || a.openai_oauth_voice != b.openai_oauth_voice ||
           a.openai_oauth_realtime_model != b.openai_oauth_realtime_model;
}

// Отмена не ждёт завершения запроса или TLS и никогда не закрывает уже переданный сокет.
void ChatGptStandby::invalidate() {
    Lease old;
    std::lock_guard<std::mutex> lock(mu_);
    ++revision_;
    cancel_.store(true);
    if (in_flight_) in_flight_->request_abort();
    old = std::move(ready_);
    login_ = 0;
    retry_ms_ = failures_ = 0;
    refresh_required_ = false;
}

// Оставляем запас на весь диалог. При отсутствии expires_at ограничиваем ожидание локальными часами.
bool ChatGptStandby::fresh(const AssistantConfig& cfg, int64_t now_ms) const {
    return ready_.ws && ready_.ws->is_connected() && voice_ == cfg.openai_oauth_voice &&
           proxy_ == cfg.openai_oauth_proxy && requested_model_ == cfg.openai_oauth_realtime_model &&
           now_ms >= created_ms_ && now_ms - created_ms_ < 45 * 60 * 1000 &&
           (!ready_.expires_at || ready_.expires_at > std::time(nullptr) + cfg.max_session_sec + 15);
}

// recv_frame отвечает на входящие Ping самостоятельно; только новый Pong подтверждает наш Ping.
bool ChatGptStandby::probe(TlsWsClient& ws, int64_t now_ms) {
    WsFrame frame;
    std::string err;
    // Нулевой таймаут читает лишь уже расшифрованные байты, не опрашивая сетевой дескриптор.
    const auto result = ws.recv_frame(frame, 6, err);
    if (result == WsRecvStatus::Frame) {
        json::Value msg;
        if (frame.opcode != 1 || !json::Parser::parse(frame.payload, msg) || !msg.get("type") ||
            msg.get("type")->as_str() != "rate_limits.updated") return false;
    } else if (result != WsRecvStatus::Timeout) return false;
    if (waiting_pong_ && ws.pong_count() != previous_pongs_) waiting_pong_ = false;
    if (waiting_pong_) return now_ms - ping_ms_ < 10000;
    if (now_ms - ping_ms_ < 25000) return true;
    ping_ms_ = now_ms;
    previous_pongs_ = ws.pong_count();
    waiting_pong_ = true;
    return ws.send_ping();
}

// Вызывается одним фоновым потоком. Под блокировкой только передача владения, не сетевое ожидание.
void ChatGptStandby::tick(uint64_t rev, const AssistantConfig& cfg, const Mint& mint, const Login& login,
                          const char* ca, Clock now) {
    const auto generation = login ? login() : 0;
    Lease lease, expired;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (rev != revision_.load() || in_flight_) return;
        if (generation != login_) {
            expired = std::move(ready_);
            login_ = generation;
            retry_ms_ = failures_ = 0;
            refresh_required_ = false;
        }
        if (!generation || !mint || !enabled(cfg) || !cfg.enabled || !cfg.wake_word_enabled ||
            refresh_required_ || now() < retry_ms_) return;
        if (ready_.ws && !fresh(cfg, now())) expired = std::move(ready_);
        lease = std::move(ready_);
        cancel_.store(false);
        if (!lease.ws) {
            lease = Lease{};
            lease.ws = std::make_unique<TlsWsClient>();
            lease.login = generation;
            created_ms_ = now();
            voice_ = cfg.openai_oauth_voice;
            proxy_ = cfg.openai_oauth_proxy;
            requested_model_ = cfg.openai_oauth_realtime_model;
        }
        in_flight_ = lease.ws.get();
    }
    expired.ws.reset();
    const bool probing = lease.ws->is_connected();
    std::string err;
    const bool ok = probing ? probe(*lease.ws, now()) : prepare(lease, cfg, mint, ca, cancel_, now, err);
    const auto current = login();
    std::lock_guard<std::mutex> lock(mu_);
    in_flight_ = nullptr;
    if (cancel_.load() || generation != current || rev != revision_.load()) return;
    if (ok) {
        if (!probing) {
            ping_ms_ = now();
            waiting_pong_ = false;
        }
        ready_ = std::move(lease);
        if (fresh(cfg, now())) {
            if (now() - created_ms_ > 60000) failures_ = 0;
            retry_ms_ = 0;
            return;
        }
        expired = std::move(ready_);
    }
    refresh_required_ = err == "standby_refresh_required";
    retry_ms_ = now() + (15000LL << std::min(failures_, 5u));
    ++failures_;
}

// Любой голосовой запуск имеет приоритет над незавершённым прогревом. Резерв используется один раз.
ChatGptStandby::Lease ChatGptStandby::take(const AssistantConfig& cfg, uint64_t login, int64_t now_ms) {
    Lease old;
    std::lock_guard<std::mutex> lock(mu_);
    ++revision_;
    cancel_.store(true);
    if (in_flight_) in_flight_->request_abort();
    if (refresh_required_) {
        refresh_required_ = false;
        retry_ms_ = 0;
    }
    if (enabled(cfg) && cfg.enabled && cfg.wake_word_enabled && login && login == ready_.login && fresh(cfg, now_ms))
        return std::move(ready_);
    old = std::move(ready_);
    return {};
}

// Проверяем соединение реальной настройкой диалога, пока голос ещё находится в очереди станции.
bool ChatGptStandby::activate(TlsWsClient& ws, const std::string& update, std::string& ack,
                              const std::atomic<bool>& abort, Clock now) {
    int64_t expiry = 0;
    const auto deadline = now() + 1500;
    return !abort.load() && ws.send_text(update) && wait_event(ws, "session.updated", ack, expiry, abort, now, deadline) &&
           (!expiry || expiry > std::time(nullptr) + 15);
}

// Учитываем только подтверждённую готовность, не попытку захвата резерва.
void ChatGptStandby::record_ready(bool warm, int64_t elapsed_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    if (warm) ++hits_;
    last_warm_ = warm;
    last_ready_ms_ = elapsed_ms;
}

// Диагностика не содержит идентификаторов сессии, данных входа или текста диалога.
json::Value ChatGptStandby::status(const AssistantConfig& cfg, bool muted, bool active, uint64_t login) const {
    using json::Value;
    std::lock_guard<std::mutex> lock(mu_);
    const char* state = !enabled(cfg) ? "off" :
        !cfg.enabled || !cfg.wake_word_enabled || muted || !login ? "paused" : active ? "active" :
        login != login_ ? "connecting" : refresh_required_ ? "paused" : ready_.ws ? "ready" :
        in_flight_ || !retry_ms_ ? "connecting" : "backoff";
    Value obj = Value::make_obj();
    obj["state"] = Value::make_str(state);
    obj["hits"] = Value::make_int(hits_);
    obj["lastReadyMs"] = Value::make_int(last_ready_ms_);
    obj["lastWarm"] = Value::make_bool(last_warm_);
    return obj;
}
} // namespace openstation
