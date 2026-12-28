// Автономный прогон настоящего AssistantManager с синтетическим звуком и подменённым WebSocket.
#include "assistant/assistant_manager.hpp"
#include <cassert>
#include <thread>
using namespace openstation;
using namespace std::chrono_literals;
namespace {
enum Scenario { Warm, DropBeforeAck, DropAfterAck, DropAfterPcm, WriteFail, Cold, AccountChanged, StaleTool };
Scenario scenario;
std::atomic<uint64_t> login_generation{1};
std::atomic<int> chimes, warm_mints, cold_mints, packets, commits, connections, updates, closes, tools;
std::string prefix;
const std::string created = R"({"type":"session.created"})";
const std::string updated = R"({"type":"session.updated"})";

// Ожидаем изменения состояния без зависимости от относительной скорости двух потоков.
template <typename F> void until(F predicate) {
    auto deadline = std::chrono::steady_clock::now() + 6s;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(5ms);
    assert(predicate());
}
}

namespace openstation {
// В этом сценарии обращение к реальной сети — ошибка теста.
bool ensure_sntp_time(int, bool) { assert(false); return false; }
// Один клиент — одна локальная очередь событий. Ни TLS, ни DNS не используются.
TlsWsClient::~TlsWsClient() { close(); }
void TlsWsClient::close() { if (connected_.exchange(false)) ++closes; rx_buf_.clear(); }
void TlsWsClient::request_abort() { abort_req_ = true; }
void TlsWsClient::send_close(uint16_t) { close(); }
bool TlsWsClient::send_ping(const std::string&) { return true; }
bool TlsWsClient::connect(const std::string& host, int port, const std::string&, const std::string&,
                          std::string&, int, const std::string&, bool,
                          const std::vector<std::pair<std::string,std::string>>& headers, WsUpgradeInfo*, bool,
                          const std::atomic<bool>* cancel) {
    assert(!cancel || !cancel->load());
    assert(host == "api.openai.com" && port == 443 && headers.at(0).second == "Bearer fake");
    assert(!connected_ && ++connections <= 2);
    abort_req_ = false;
    connected_ = true;
    rx_buf_ = {'c'};
    return true;
}

// Ошибки имитируются непосредственно на границе готовности, а не только на этапе выдачи ключа.
bool TlsWsClient::send_text(const std::string& raw) {
    json::Value msg;
    assert(json::Parser::parse(raw,msg));
    const auto type = msg.get("type")->as_str();
    if (type == "session.update") {
        const auto n = ++updates;
        if (n == 1 && scenario != Cold) {
            assert(chimes == 0 && msg.get("session")->get("instructions")->as_str().empty());
        } else {
            assert(chimes == 1 && !msg.get("session")->get("instructions")->as_str().empty());
        }
        if (n == 2 && scenario == DropBeforeAck) rx_buf_.push_back('x');
        else rx_buf_.push_back('u');
        if (n == 2 && scenario == DropAfterAck) rx_buf_.push_back('x');
        if (n == 2 && scenario == StaleTool) rx_buf_.push_back('t');
        if (n == 2 && scenario == AccountChanged) rx_buf_.push_back('a');
    } else if (type == "input_audio_buffer.append") {
        assert(chimes == 1);
        if (scenario == WriteFail && connections == 1) return false;
        if (!packets) prefix = msg.get("audio")->as_str();
        ++packets;
        if (scenario == DropAfterPcm && packets == 1) rx_buf_.push_back('x');
    } else if (type == "input_audio_buffer.commit") ++commits;
    else assert(type == "response.create" && chimes == 1);
    return true;
}
WsRecvStatus TlsWsClient::recv_frame(WsFrame& frame,int timeout,std::string&) {
    if (abort_req_) return WsRecvStatus::Closed;
    if (rx_buf_.empty()) {
        if (timeout) std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
        return WsRecvStatus::Timeout;
    }
    const auto event = rx_buf_.front();
    rx_buf_.erase(rx_buf_.begin());
    if (event == 'x') { close(); return WsRecvStatus::Closed; }
    frame.opcode = 1;
    if (event == 'a') {
        // Между подтверждением и первым append меняется учётная запись.
        ++login_generation;
        return WsRecvStatus::Timeout;
    }
    frame.payload = event == 'c' ? created : updated;
    if (event == 't') frame.payload = R"({"type":"response.function_call_arguments.done","call_id":"stale","name":"test","arguments":"{}"})";
    return WsRecvStatus::Frame;
}
} // namespace openstation

// Проверяем заодно порядок звонка, отсутствие дубликатов, MUTE и возврат к холодному пути.
static void run(Scenario which) {
    scenario = which;
    login_generation = 1;
    prefix.clear();
    chimes = warm_mints = cold_mints = connections = closes = packets = commits = updates = tools = 0;
    AssistantConfig cfg;
    cfg.mode = "gemini"; cfg.routing = "chatgpt_oauth"; cfg.name = "Алиса";
    cfg.openai_oauth_standby = which != Cold;
    cfg.enabled = cfg.wake_word_enabled = cfg.chime_enabled = true;
    cfg.quick_commands = cfg.quick_music_commands = false;
    cfg.pre_roll_ms = 500;
    AssistantCallbacks cb;
    cb.play_wake_chime = []{ ++chimes; };
    cb.is_chatgpt_oauth_logged_in = []{ return true; };
    cb.chatgpt_login_generation = []{ return login_generation.load(); };
    cb.mint_chatgpt_realtime_key = [](const auto& c, auto& key, auto& model, auto&, auto&, const auto*, bool warm) {
        if (warm) { assert(!chimes); ++warm_mints; }
        else { assert(chimes == 1); ++cold_mints; }
        key = "fake"; model = c.openai_oauth_realtime_model;
        return true;
    };
    cb.execute_tool = [](const auto&, const auto&, const auto*){ ++tools; return json::Value{}; };
    AssistantManager manager;
    assert(manager.start(cfg, cb));
    auto state = [&]{ return manager.get_status_json().get("oauthStandby")->get("state")->as_str(); };
    if (which == Cold) assert(state() == "off");
    else {
        until([&]{return state() == "ready";});
        if (which == Warm) {
            manager.set_mic_muted(true);
            assert(state() == "paused" && !manager.trigger_native_wake_session());
            until([]{ return closes == 1; });
            updates = connections = closes = warm_mints = 0;
            manager.set_mic_muted(false);
            until([&]{return state() == "ready";});
        }
    }
    assert(!packets && !tools && !commits);
    std::vector<int16_t> pcm(3200, 1700);
    manager.feed_audio_16k(pcm.data(),pcm.size(),1700,20);
    assert(manager.trigger_native_wake_session());
    until([&]{return packets >= 2 || !manager.is_active();});
    if (which == DropAfterPcm) until([&]{return !manager.is_active();});
    manager.stop();
    const auto status = manager.get_status_json();
    const auto& standby = *status.get("oauthStandby");
    assert(standby.get("hits")->as_int() == (which == Warm || which == DropAfterPcm));
    assert(!tools && chimes == 1 && commits <= 1 && connections == closes);
    assert(warm_mints == (which != Cold));
    if (which == AccountChanged) {
        assert(login_generation == 2 && !cold_mints && !packets && !commits);
        return;
    }
    assert(packets == 2);
    assert(cold_mints == (which != Warm && which != DropAfterPcm));
    static std::string first;
    if (which == Cold) first = prefix;
    assert(!prefix.empty() && prefix == first);
}
int main() {
    for (auto which : {Cold, Warm, DropBeforeAck, DropAfterPcm, DropAfterAck, WriteFail, AccountChanged, StaleTool}) run(which);
}
