#include "assistant/openai_live.hpp"
#include "assistant/tls_ws_client.hpp"
#include "utils/base64.hpp"
#include "utils/json_min.hpp"

#include <algorithm>
#include <cassert>
#include <deque>
#include <string>
#include <utility>
#include <vector>

using namespace openstation;
using json::Value;

namespace {
constexpr const char* started = R"({"type":"session.started","session":{"id":"test","model":"gpt-live-1.2"}})";
constexpr const char* closed = R"({"type":"session.closed","reason":"close_requested","usage":{"seconds":3}})";
constexpr const char* sound = R"({"type":"session.output_audio.delta","delta":"AQD/fwCA"})";

struct Script {
    int64_t ms = 0;
    std::deque<std::pair<int64_t, std::string>> incoming;
    std::vector<std::pair<int64_t, Value>> sent;
    bool disconnect = false;
    bool fail_send = false;
} script;

// Время движется только при чтении сокета. Зависший цикл оборвёт тест, а не стенд.
int64_t now_ms() {
    assert(script.ms < 30000);
    return script.ms;
}

// Получаем типы и порядок всех отправленных кадров, включая кадры тишины.
std::string sent_type(size_t index) {
    return script.sent.at(index).second.get("type")->as_str();
}
} // namespace

namespace openstation {
// Вместо сетевого клиента линкуем только три метода, нужные реальному циклу Live.
TlsWsClient::~TlsWsClient() = default;

// Секреты аутентификации не должны попасть в сообщения протокола.
bool TlsWsClient::send_text(const std::string& raw) {
    assert(raw.find("secret-test") == std::string::npos);
    Value event;
    assert(json::Parser::parse(raw, event));
    script.sent.emplace_back(script.ms, std::move(event));
    return !script.fail_send;
}

// Выдаём не более одного запланированного события за вызов.
WsRecvStatus TlsWsClient::recv_frame(WsFrame& frame, int timeout, std::string&) {
    if (script.disconnect) return WsRecvStatus::Closed;
    if (script.incoming.empty() || script.incoming.front().first > script.ms + timeout) {
        script.ms += timeout;
        return WsRecvStatus::Timeout;
    }
    script.ms = std::max(script.ms, script.incoming.front().first);
    frame.opcode = 1;
    frame.payload = std::move(script.incoming.front().second);
    script.incoming.pop_front();
    return WsRecvStatus::Frame;
}
} // namespace openstation

// Проверяем тот же цикл, что и при работе с микрофоном и при ручной проверке связи.
int main() {
    TlsWsClient ws;
    AssistantConfig cfg;
    cfg.openai_model = openai_live::kModel;
    cfg.openai_api_key = "secret-test";
    cfg.routing = "chatgpt_oauth";
    assert(!openai_live::selected(cfg));
    assert(!openai_live::run(ws, cfg, now_ms, nullptr).error.empty() && script.sent.empty());
    cfg.mode = "openai";
    cfg.follow_up_sec = 0;
    assert(openai_live::selected(cfg));
    assert(cfg.voice_barge_in_mode == "name");
    assert(cfg.caller_voice_lock && !cfg.topic_memory_enabled);
    assert(std::string(openai_live::kPath) == "/v1/live/sessions");
    auto other = cfg;
    assert(!openai_live::settings_changed(other, cfg));
    other.openai_model = "gpt-realtime-2.1-mini";
    assert(openai_live::settings_changed(other, cfg) && openai_live::settings_changed(cfg, other));
    other = cfg;
    other.voice_barge_in_mode = "off";
    assert(openai_live::settings_changed(other, cfg));
    other.voice_barge_in_mode = "commands";
    assert(openai_live::settings_changed(other, cfg));
    other = cfg;
    other.voice_barge_in_sensitivity = "high";
    assert(openai_live::settings_changed(other, cfg));
    other = cfg;
    other.caller_voice_lock = false;
    assert(openai_live::settings_changed(other, cfg));
    // GPT-Live-1.2 не использует тематическую память и всегда отключает серверное хранение.
    other = cfg;
    other.topic_memory_enabled = true;
    assert(!openai_live::settings_changed(other, cfg));

    Value probe = Value::make_obj();
    probe["provider"] = Value::make_str("openai");
    assert(!openai_live::probe_confirmed(probe));
    probe["openaiModel"] = Value::make_str(openai_live::kModel);
    assert(!openai_live::probe_confirmed(probe));
    probe["confirmLive"] = Value::make_int(1);
    assert(!openai_live::probe_confirmed(probe));
    probe["confirmLive"] = Value::make_bool(true);
    assert(openai_live::probe_confirmed(probe));
    probe["provider"] = Value::make_str("chatgpt_oauth");
    assert(!openai_live::probe_confirmed(probe));

    for (const auto* mode : {"off", "name", "natural", "commands", "full", "smart"}) {
        cfg.voice_barge_in_mode = mode;
        assert(openai_live::allow_input(cfg, false, false, false));
        assert(!openai_live::allow_input(cfg, true, false, false));
        assert(!openai_live::allow_input(cfg, true, true, true));
        assert(!openai_live::allow_input(cfg, true, true, false));
        assert(openai_live::allow_input(cfg, true, true, false, true) == cfg.speech_voice_barge_in());
        assert(!openai_live::allow_input(cfg, true, false, false, true));
        assert(!openai_live::allow_input(cfg, true, true, true, true));
    }
    cfg.voice_barge_in_mode = "name";
    cfg.echo_guard = false;
    assert(!openai_live::allow_input(cfg, true, true, false, true));
    cfg.voice_barge_in_mode = "natural";
    cfg.echo_guard = false;
    assert(!openai_live::allow_input(cfg, true, true, true, true));
    assert(openai_live::allow_input(cfg, true, true, false, true));
    cfg.caller_voice_lock = false;
    assert(!openai_live::allow_input(cfg, true, true, false, true));
    cfg.caller_voice_lock = true;
    assert(!openai_live::allow_input(cfg, true, true, true, false));
    cfg.echo_guard = true;
    cfg.voice_barge_in_mode = "full";
    // Даже при включённой локальной тематической памяти в Live-сессии store остаётся false.
    cfg.topic_memory_enabled = true;

    script.incoming = {{20, started}, {21, sound}, {22, closed}};
    auto result = openai_live::run(ws, cfg, now_ms, nullptr);
    assert(result.error.empty() && result.finalized && result.ready_ms == 20 && result.first_audio_ms == -1);
    assert(script.sent.size() == 2 && sent_type(0) == "session.start" && sent_type(1) == "session.close");
    const auto& session = script.sent.front().second.obj_val.at("session");
    assert(session.get("model")->as_str() == "gpt-live-1.2");
    assert(!session.get("store")->as_bool(true));
    assert(session.get("delegation")->get("type")->as_str() == "client");
    assert(!session.get("tools") && !session.get("delegation")->get("responses"));
    assert(session.get("audio")->get("format")->get("rate")->as_int() == 16000);
    assert(session.get("audio")->get("format")->get("type")->as_str() == "audio/pcm");
    assert(session.get("audio")->get("output")->get("voice")->as_str() == "marin");

    // Предзапись не теряется, вход не останавливается на время ответа, поздний вывод отбрасывается.
    script = {};
    script.incoming = {{5, sound}, {100, started}, {125, sound},
        {170, R"({"type":"session.input_transcript.delta","delta":"уточнение"})"},
        {180, R"({"type":"session.delegation.created","delegation":{"id":"job","target":"client"}})"},
        {215, R"({"type":"session.usage.updated","usage":{"seconds":2}})"},
        {800, sound}, {1300, sound}, {1350, closed}};
    std::vector<int16_t> microphone(1600, 0);
    microphone.front() = 123;
    microphone.back() = 456;
    int played = 0;
    bool speaking = false;
    openai_live::Audio audio;
    audio.set_speaking = [&](bool active) { speaking = active; };
    audio.take_input = [&](std::vector<int16_t>& pcm) {
        assert(script.ms >= 100);
        if (!microphone.empty()) pcm.swap(microphone);
    };
    audio.play = [&](const int16_t* pcm, size_t count) {
        assert(speaking && count == 3 && pcm[0] == 1 && pcm[1] == 32767 && pcm[2] == -32768);
        ++played;
    };
    audio.playing = [] { return script.ms < 750; };
    audio.last_speech_ms = [] { return int64_t{0}; };
    audio.cancelled = [] { return false; };
    result = openai_live::run(ws, cfg, now_ms, &audio);
    assert(result.error.empty() && result.finalized && result.usage_seconds == 3 && played == 2 && !speaking);
    assert(result.ready_ms == 100 && result.first_audio_ms == 125);
    assert(script.sent.size() == 5 && sent_type(0) == "session.start");
    assert(sent_type(1) == "session.input_audio.append" && sent_type(2) == sent_type(1));
    assert(script.sent[1].first == 100 && script.sent[2].first >= 150);
    const auto first = b64::decode(script.sent[1].second.get("audio")->as_str());
    const auto second = b64::decode(script.sent[2].second.get("audio")->as_str());
    assert(first.size() == 1600 && first[0] == 123 && second.size() == 1600 && second[1598] == 200 && second[1599] == 1);
    assert(sent_type(3) == "session.commentary.append" && script.sent[3].second.get("delegation_id")->as_str() == "job");
    assert(sent_type(4) == "session.close" && script.sent[4].first == 1250);

    // Учитываем реальную очередь плеера, даже если сеть давно не передаёт аудио.
    script = {};
    script.incoming = {{100, started}, {110, sound}, {760, sound}, {800, closed}};
    result = openai_live::run(ws, cfg, now_ms, &audio);
    assert(result.finalized && result.error.empty() && played == 3 && script.sent.back().first == 750);
    played = 0;

    for (const auto* invalid : {R"({"type":"session.started","session":{"model":"gpt-realtime-2.1"}})",
                                R"({"type":"session.started","session":{}})",
                                R"({"type":"error","error":{"code":"invalid_model","message":"secret-test"}})",
                                R"({"type":"error","error":{"code":null}})", "broken"}) {
        script = {};
        script.incoming = {{1, invalid}};
        result = openai_live::run(ws, cfg, now_ms, &audio);
        assert(result.ready_ms < 0 && !result.error.empty() && result.error.find("secret-test") == std::string::npos);
        assert(script.sent.size() == 1);
    }
    for (const auto* bad : {"AQ==", "!!!!", "AQAA", "AAAB????"}) {
        script = {};
        script.incoming = {{100, started}, {101, std::string(R"({"type":"session.output_audio.delta","delta":")") + bad + "\"}"}};
        result = openai_live::run(ws, cfg, now_ms, &audio);
        assert(!result.error.empty() && result.first_audio_ms < 0 && played == 0);
    }
    script = {};
    script.incoming = {{100, started}, {110, R"({"type":"session.output_audio.delta","delta":"AAAAAA=="})"}, {8200, closed}};
    result = openai_live::run(ws, cfg, now_ms, &audio);
    assert(result.finalized && result.error.empty() && played == 0 && script.sent.back().first == 8100);
    script = {};
    result = openai_live::run(ws, cfg, now_ms, &audio);
    assert(!result.error.empty() && script.ms == 5000 && script.sent.size() == 1);
    script = {};
    script.incoming = {{100, started}};
    result = openai_live::run(ws, cfg, now_ms, nullptr);
    assert(!result.finalized && !result.error.empty() && script.ms == 1600);
    script = {};
    script.disconnect = true;
    assert(!openai_live::run(ws, cfg, now_ms, &audio).error.empty());
    script = {};
    script.fail_send = true;
    assert(!openai_live::run(ws, cfg, now_ms, &audio).error.empty());
    script = {};
    script.incoming = {{100, started}, {110, sound}};
    audio.cancelled = [] { return script.ms >= 100; };
    result = openai_live::run(ws, cfg, now_ms, &audio);
    assert(script.sent.size() == 1 && result.error.empty() && !result.finalized && played == 0);

    // При MUTE во время передачи даже оставшаяся часть предзаписи не уходит на сервер.
    script = {};
    script.incoming = {{100, started}, {130, sound}};
    microphone.assign(16000, 50);
    audio.cancelled = [] { return script.ms >= 130; };
    result = openai_live::run(ws, cfg, now_ms, &audio);
    assert(!result.finalized && result.error.empty() && played == 0);
    assert(script.sent.size() == 4 && sent_type(3) == "session.input_audio.append");
    assert(script.sent.back().first == 120);
}
