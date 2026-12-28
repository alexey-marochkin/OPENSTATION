#include "assistant/chatgpt_standby.hpp"
#include "assistant/openai_realtime.hpp"

#include <cassert>
#include <ctime>
#include <deque>
#include <future>

using namespace openstation;
using json::Value;

namespace {
const std::string created = R"({"type":"session.created","session":{"expires_at":)" +
                            std::to_string(std::time(nullptr) + 3600) + "}}";
const std::string updated = R"({"type":"session.updated"})";
struct Script {
    int64_t ms = 100;
    int mints = 0, pings = 0, sockets = 0;
    std::deque<std::string> input{created, R"({"type":"conversation.created"})", updated};
    std::vector<Value> sent;
    bool fail_send = false;
} script;

// Время ожидания не зависит от скорости стенда и не требует реального сна.
int64_t now_ms() { return script.ms; }

struct Fixture {
    ChatGptStandby reserve;
    AssistantConfig cfg;
    uint64_t generation = 1;
    ChatGptStandby::Mint mint = [](const AssistantConfig& c, auto& key, auto& model, auto& hosts,
                                    auto&, const auto* abort, bool standby) {
        assert(standby && !abort->load());
        ++script.mints;
        key = "fake-ephemeral";
        model = c.openai_oauth_realtime_model;
        hosts = {"test-route"};
        return true;
    };

    // Маркеры приватных полей не должны попасть в фоновое сообщение.
    Fixture() {
        script = Script{};
        cfg.mode = "gemini";
        cfg.routing = "chatgpt_oauth";
        cfg.openai_oauth_standby = cfg.enabled = cfg.wake_word_enabled = true;
        cfg.system_prompt = cfg.openai_api_key = "not-for-idle";
        cfg.memory_notes = {"not-for-idle"};
    }

    // Выполняем тот же шаг, что и в фоновом потоке станции.
    void tick() { reserve.tick(reserve.revision(), cfg, mint, [&]{ return generation; }, "test-ca", now_ms); }
    std::string state() { return reserve.status(cfg, false, false, generation).get("state")->as_str(); }
    auto take() { return reserve.take(cfg, generation, now_ms()); }
};
} // namespace

namespace openstation {
// Подменён только транспорт. Тест не линкуется с сетевым клиентом и не открывает сокеты.
TlsWsClient::~TlsWsClient() { if (connected_) --script.sockets; }
void TlsWsClient::request_abort() { abort_req_ = true; }
bool TlsWsClient::connect(const std::string& host, int port, const std::string& path, const std::string& ca,
                          std::string&, int, const std::string& route, bool,
                          const std::vector<std::pair<std::string,std::string>>& headers, WsUpgradeInfo*, bool,
                          const std::atomic<bool>* cancel) {
    assert(cancel && !cancel->load());
    assert(host == "api.openai.com" && port == 443 && ca == "test-ca" && route == "test-route");
    assert(path == "/v1/realtime?model=gpt-realtime-1.5");
    assert(headers.size() == 1 && headers.front().second == "Bearer fake-ephemeral");
    ++script.sockets;
    assert(script.sockets == 1);
    connected_ = true;
    return true;
}

// Запоминаем все исходящие кадры, чтобы обнаружить даже краткую передачу звука или истории.
bool TlsWsClient::send_text(const std::string& raw) {
    if (script.fail_send) return false;
    assert(raw.find("fake-ephemeral") == std::string::npos && raw.find("not-for-idle") == std::string::npos);
    Value event;
    assert(json::Parser::parse(raw, event));
    script.sent.push_back(std::move(event));
    return true;
}
bool TlsWsClient::send_ping(const std::string&) { ++script.pings; return true; }

// Как и реальный клиент, поглощаем Pong и отдельно считаем его, не передавая наверх.
WsRecvStatus TlsWsClient::recv_frame(WsFrame& frame, int timeout, std::string&) {
    assert(timeout > 0);
    if (script.input.empty()) { script.ms += timeout; return WsRecvStatus::Timeout; }
    frame.opcode = 1;
    frame.payload = std::move(script.input.front());
    script.input.pop_front();
    if (frame.payload == "pong") { ++pong_count_; return WsRecvStatus::Timeout; }
    if (frame.payload == "close") return WsRecvStatus::Closed;
    return WsRecvStatus::Frame;
}
} // namespace openstation

// Проверяем независимость от API-ключа, запрет неявного запуска и привязку к поколению входа.
static void test_guards() {
    Fixture f;
    const auto valid = f.cfg;
    f.cfg.openai_oauth_standby = false;
    f.tick();
    assert(f.state() == "off");
    f.cfg = valid; f.cfg.mode = "openai"; f.tick();
    f.cfg = valid; f.cfg.routing = "live"; f.tick();
    f.cfg = valid; f.cfg.openai_oauth_realtime_model = "gpt-live-1.2"; f.tick();
    f.cfg = valid; f.cfg.wake_word_enabled = false; f.tick();
    f.cfg = valid; f.cfg.enabled = false; f.tick();
    f.cfg = valid; f.generation = 0; f.tick();
    assert(f.state() == "paused" && script.mints == 0);
    f.generation = 1; f.tick();
    assert(f.state() == "ready");
    f.generation = 2;
    assert(!f.take().ws && script.sockets == 0);
    for (auto field : {&AssistantConfig::openai_oauth_voice, &AssistantConfig::openai_oauth_proxy,
                       &AssistantConfig::openai_oauth_realtime_model}) {
        f.cfg = valid;
        script.input = {created, updated};
        f.tick();
        f.cfg.*field = "changed";
        assert(ChatGptStandby::changed(valid, f.cfg));
        assert(!f.take().ws && !script.sockets);
    }
}

// Настоящий протокольный адаптер получает новый контекст только при передаче одному диалогу.
static void test_handoff() {
    Fixture f;
    f.tick();
    assert(script.sent.size() == 1 && script.sent[0].get("type")->as_str() == "session.update");
    const auto& idle = *script.sent[0].get("session");
    assert(idle.get("instructions")->as_str().empty() && idle.get("tools")->arr_val.empty());
    assert(idle.get("tool_choice")->as_str() == "none");
    assert(idle.get("audio")->get("input")->get("transcription")->is_null());
    script.ms += 25000; f.tick();
    assert(script.pings == 1);
    script.input = {"pong"}; f.tick();
    script.ms += 11000; f.tick();
    assert(f.state() == "ready" && script.sent.size() == 1);
    auto lease = f.take();
    assert(lease.ws && lease.login == 1 && !f.take().ws && script.mints == 1);
    f.reserve.invalidate();
    assert(lease.ws->is_connected());
    openai_rt::SessionParams params;
    params.instructions = "fresh-context";
    openai_rt::Session session(params);
    std::string ack;
    std::atomic<bool> abort{false};
    script.input = {updated};
    assert(ChatGptStandby::activate(*lease.ws, session.session_update(lease.expires_at), ack, abort, now_ms));
    assert(script.sent.size() == 2 && script.sent.back().dump(-1).find("fresh-context") != std::string::npos);
    std::vector<std::string> tx;
    const auto events = session.on_server_frame(ack, now_ms(), tx);
    assert(session.ready() && events.size() == 1 && tx.empty() && session.expires_at() == lease.expires_at);
    assert(session.expires_at() > std::time(nullptr));
    session.restore_context({{"user", "previous-phrase"}}, tx);
    assert(tx.size() == 1 && tx[0].find("previous-phrase") != std::string::npos);
    f.reserve.record_ready(true, 180);
    const auto diag = f.reserve.status(f.cfg, false, true, 1);
    assert(diag.get("state")->as_str() == "active" && diag.get("hits")->as_int() == 1);
    f.reserve.record_ready(false, 2600);
    const auto cold = f.reserve.status(f.cfg, false, false, 1);
    assert(cold.get("hits")->as_int() == 1 && !cold.get("lastWarm")->as_bool() && cold.get("lastReadyMs")->as_int() == 2600);
}

// Истёкший резерв, отсутствие Pong, обрыв и ошибка сервера не порождают плотного цикла запросов.
static void test_expiry_and_backoff() {
    Fixture f;
    f.tick();
    script.ms += 45 * 60 * 1000;
    script.input = {created, updated}; f.tick();
    assert(f.state() == "ready" && script.mints == 2 && script.sockets == 1);
    script.ms += 25000; f.tick();
    script.ms += 10000; f.tick();
    assert(f.state() == "backoff" && script.sockets == 0);
    f.tick(); assert(script.mints == 2);
    script.ms += 15000;
    script.input = {created, updated, "close"}; f.tick(); f.tick();
    assert(f.state() == "backoff" && !f.take().ws);
    script.ms += 15000; f.tick(); assert(script.mints == 3);
    for (const auto& event : {std::string(R"({"type":"error"})"), std::string(R"({"type":"response.function_call_arguments.done"})"),
                              std::string(R"({"type":"session.updated","session":{"expires_at":1}})")}) {
        f.reserve.invalidate();
        script.input = {created, event}; f.tick();
        assert(!f.take().ws && f.state() == "backoff");
    }
    for (auto& frame : script.sent) assert(frame.get("type")->as_str() == "session.update");
}

// Вызов во время получения ключа не ждёт сеть и не даёт опоздавшему результату вернуться в резерв.
static void test_cancel() {
    Fixture f;
    std::promise<void> started, release;
    f.mint = [&](const auto&, auto&, auto&, auto&, auto&, const auto* cancel, bool) {
        started.set_value();
        release.get_future().wait();
        assert(cancel->load());
        return false;
    };
    auto task = std::async(std::launch::async, [&]{ f.tick(); });
    started.get_future().wait();
    assert(!f.take().ws);
    release.set_value(); task.get();
    assert(script.sockets == 0 && script.sent.empty());
    f.mint = [](const auto&, auto&, auto&, auto&, auto& err, const auto*, bool) {
        ++script.mints; err = "standby_refresh_required"; return false;
    };
    f.tick(); script.ms += 3600000; f.tick();
    assert(script.mints == 1 && f.state() == "paused");
    assert(!f.take().ws); f.tick(); assert(script.mints == 2);
    const auto revision = f.reserve.revision();
    f.reserve.invalidate();
    f.reserve.tick(revision, f.cfg, f.mint, []{ return 1; }, "test-ca", now_ms);
    assert(script.mints == 2 && f.reserve.status(f.cfg, true, false, 1).get("state")->as_str() == "paused");
}

// До подтверждения активации возможен только один session.update, а не отправка пользовательского ввода.
static void test_failed_activation() {
    for (const std::string reason : {"close", "timeout", "abort", "write", "error"}) {
        Fixture f;
        f.tick();
        auto lease = f.take();
        assert(lease.ws);
        if (reason == "close") script.input = {"close"};
        if (reason == "error") script.input = {R"({"type":"error"})"};
        script.fail_send = reason == "write";
        std::atomic<bool> abort{reason == "abort"};
        std::string ack;
        openai_rt::Session session({});
        assert(!ChatGptStandby::activate(*lease.ws, session.session_update(0), ack, abort, now_ms));
        assert(!f.take().ws && script.ms <= 1600 && ack.empty());
        assert(script.sent.size() == (abort || script.fail_send ? 1u : 2u));
    }
}

int main() {
    test_guards();
    test_handoff();
    test_expiry_and_backoff();
    test_cancel();
    test_failed_activation();
}
