// Автономный прогон настоящего AssistantManager с синтетическим звуком и подменённым WebSocket.
#include "assistant/assistant_manager.hpp"
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <thread>
using namespace openstation;
using namespace std::chrono_literals;
namespace {
enum Scenario { Warm, DropBeforeAck, DropAfterAck, DropAfterPcm, WriteFail, Cold, AccountChanged, StaleTool, Topics, Caller };
Scenario scenario;
std::atomic<uint64_t> login_generation{1};
std::atomic<int> chimes, warm_mints, cold_mints, packets, commits, connections, updates, closes, tools;
std::atomic<int> creates, with_summary;
std::atomic<bool> expect_silence, playing;
std::string expected_note;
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
    assert(!connected_ && ++connections <= (scenario == Topics ? 4 : 2));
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
    if (scenario == Topics || scenario == Caller) {
        if (type == "session.update") {
            // Сводки не должны становиться постоянным системным контекстом.
            assert(raw.find("Имеретинск") == std::string::npos);
            if (!expected_note.empty()) {
                assert(raw.find(expected_note)!=std::string::npos);
                assert(raw.find("NOT_FOR_VOICE_SESSION")==std::string::npos);
            }
            rx_buf_.push_back('u');
        } else if (type == "response.create") {
            if (raw.find("Имеретинск") != std::string::npos) ++with_summary;
            ++creates;
            rx_buf_.insert(rx_buf_.end(), {'b','m'});
            if (scenario == Caller) rx_buf_.push_back('p');
            rx_buf_.push_back('d');
        } else if (type == "input_audio_buffer.append") {
            if (expect_silence) assert(msg.get("audio")->as_str().find_first_not_of("A=") == std::string::npos);
            ++packets;
        } else if (type == "input_audio_buffer.commit") {
            ++commits;
            rx_buf_.insert(rx_buf_.end(), {'i','q'});
        } else {
            assert(type == "conversation.item.create" || type == "input_audio_buffer.clear" ||
                   type == "response.cancel" || type == "conversation.item.delete" || type == "conversation.item.truncate");
        }
        return true;
    }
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
    if (event == 'b') frame.payload = R"({"type":"response.created","response":{"id":"a1","status":"in_progress"}})";
    if (event == 'p') frame.payload = R"({"type":"response.output_audio.delta","response_id":"a1","item_id":"m1","delta":"AQABAAEA"})";
    if (event == 'm') frame.payload = creates == 2 ?
        R"({"type":"response.output_audio_transcript.delta","response_id":"a1","item_id":"m1","delta":"Для орхидеи подходит мягкая вода."})" :
        R"({"type":"response.output_audio_transcript.delta","response_id":"a1","item_id":"m1","delta":"Для поездки в Сочи подходит Имеретинская набережная."})";
    if (event == 'd') frame.payload = R"({"type":"response.done","response":{"id":"a1","status":"completed"}})";
    if (event == 'i') frame.payload = R"({"type":"input_audio_buffer.committed","item_id":"q1"})";
    if (event == 'q') frame.payload = R"({"type":"conversation.item.input_audio_transcription.completed","item_id":"q1","transcript":"Планируем поездку в Сочи летом. Что посмотреть?"})";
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
    cfg.caller_voice_lock = false; // В тесте транспорта используется постоянный сигнал, а не речь.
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
// Имитируем обычную сессию подписки без резерва. Тот же транспорт работает для текста и голоса.
static void start_dialog(AssistantManager& manager, Scenario which, const VoiceKeys& keys = {}) {
    scenario = which;
    playing = expect_silence = false;
    connections = closes = packets = commits = creates = with_summary = 0;
    AssistantConfig cfg;
    cfg.mode = "gemini";
    cfg.name = "Алиса";
    cfg.routing = "chatgpt_oauth";
    cfg.enabled = cfg.wake_word_enabled = cfg.openai_transcription = true;
    cfg.caller_voice_lock = cfg.topic_memory_enabled = true;
    cfg.quick_commands = cfg.quick_music_commands = cfg.openai_oauth_standby = false;
    cfg.voice_barge_in_mode = "name";
    cfg.vad_silence_ms = 400;
    cfg.follow_up_sec = 2;
    AssistantCallbacks cb;
    if (!keys.empty()) {
        cfg.listener = "Панель";
        cfg.memory_notes = {"NOT_FOR_VOICE_SESSION"};
        cfg.voice_barge_in_mode = "natural";
        cb.speaker_model_path = std::getenv("OS_TEST_SPEAKER_MODEL");
        cb.speaker_lib_dir = std::getenv("OS_TEST_SPEAKER_LIBS");
        cb.voice_keys = [keys]{return keys;};
        cb.resolve_listener = [](const std::string& listener, AssistantConfig& target) {
            target.listener = listener;
            target.child_profile = listener == "Детский";
            target.memory_notes = {target.child_profile ? "CHILD_NOTE_ONLY" : "COMMON_NOTE_ONLY"};
            return true;
        };
    }
    cb.is_chatgpt_oauth_logged_in = []{ return true; };
    cb.chatgpt_login_generation = []{ return login_generation.load(); };
    cb.mint_chatgpt_realtime_key = [](const auto& c, auto& key, auto& model, auto&, auto&, const auto*, bool warm) {
        assert(!warm);
        key = "fake"; model = c.openai_oauth_realtime_model;
        return true;
    };
    cb.is_playback_or_tail_active = []{ return playing.load(); };
    cb.speaker_fifo_active = []{ return playing.load(); };
    cb.play_pcm = [](const int16_t*, size_t n, int, int, uint32_t) { playing = n != 0; };
    cb.clear_playback = []{ playing = false; };
    assert(manager.start(cfg, cb));
}

// Проверяем смену темы и очистку через реальные сессии менеджера, а не только класс хранилища.
static void test_topics() {
    AssistantManager manager;
    start_dialog(manager, Topics);
    auto ask = [&](int n, const char* text) {
        assert(manager.send_text_prompt(text));
        until([&]{return creates == n && !manager.is_active();});
    };
    ask(1, "Планируем поездку в Сочи летом. Что посмотреть?");
    assert(manager.get_status_json().get("topicMemory")->get("count")->as_int() == 1);
    ask(2, "Как поливать орхидею в горшке?");
    assert(!with_summary);
    ask(3, "Вернёмся к поездке в Сочи летом. Что мы выбрали?");
    assert(with_summary == 1);
    assert(manager.clear_topic_memory());
    assert(manager.get_status_json().get("topicMemory")->get("count")->as_int() == 0);
    ask(4, "Вернёмся к поездке в Сочи летом. Что мы выбрали?");
    assert(with_summary == 1);
    manager.stop();
}

// Синтетическая вокализованная фраза с разными гармониками, без записи с микрофона.
static std::vector<int16_t> voice(double hz) {
    std::vector<int16_t> pcm(12800);
    double phase = 0;
    for (size_t i = 0; i < pcm.size(); ++i) {
        phase += 6.28318530718 * (hz + 3 * std::sin(i / 1100.0)) / 16000;
        pcm[i] = static_cast<int16_t>(3800 * std::sin(phase) + 1800 * std::sin(phase * 2) +
                                      1400 * std::sin(phase * 4) + 850 * std::sin(phase * 7));
    }
    return pcm;
}

// Ни чужое имя во время ответа, ни говорящий в паузе не должны открывать новый ход.
static void test_caller(bool interrupt_by_name) {
    AssistantManager manager;
    start_dialog(manager, Caller);
    manager.set_native_spotter_ready(true);
    std::vector<int16_t> silence(16000);
    auto feed = [&](const std::vector<int16_t>& data, float rms) {
        for (size_t i = 0; i < data.size(); i += 320)
            manager.feed_audio_16k(data.data() + i, 320, rms, 20, true, rms, 20, true);
    };
    feed(silence, 0);
    assert(!manager.trigger_native_wake_session() && !connections);
    const auto owner = voice(121), other = voice(258);
    feed(owner, 2300);
    assert(manager.trigger_native_wake_session());
    assert(manager.get_status_json().get("callerVoice")->get("locked")->as_bool());
    // Воспроизведение должно начаться реальным событием ModelAudio: один только
    // флаг физического выхода не отличает ответ от звонка при активации.
    until([&]{return creates == 1 && playing && manager.state() == AssistantState::Speaking &&
                     manager.get_status_json().get("topicMemory")->get("count")->as_int() == 1;});
    if (interrupt_by_name) {
        feed(owner, 2300);
        assert(playing && !manager.trigger_wake_session("стоп") && playing);
        assert(manager.trigger_wake_session("Алиса") && !playing);
        assert(manager.state() == AssistantState::Listening);
        assert(connections == 1);
        manager.set_mic_muted(true);
        assert(!manager.get_status_json().get("callerVoice")->get("locked")->as_bool());
        manager.stop();
        return;
    }
    feed(other, 2300);
    assert(!manager.trigger_wake_session("stock") && playing);
    assert(manager.get_status_json().get("callerVoice")->get("rejected")->as_int() == 1);
    playing = false;
    until([&]{return manager.state() == AssistantState::Listening;});
    feed(silence, 0);
    until([&]{return packets >= 12;});
    expect_silence = true;
    const int before = packets;
    feed(other, 2300);
    until([&]{return packets > before;});
    assert(manager.get_status_json().get("callerVoice")->get("rejected")->as_int() > 1);
    until([&]{return !manager.is_active();});
    assert(creates == 1 && commits == 1);
    manager.stop();
    assert(!manager.get_status_json().get("callerVoice")->get("locked")->as_bool());
}

// На настоящих весах проверяем, что выбор по имени происходит до session.update,
// а нераспознанный собеседник не получает заметки профиля, выбранного в панели.
static void test_family(const char* path) {
    const auto* libs = std::getenv("OS_TEST_SPEAKER_LIBS");
    const auto* base = std::getenv("OS_TEST_SPEAKER_PCM");
    assert(libs && base);
    SpeakerModel model;
    assert(model.load(path, libs));
    auto read_pcm = [&](const std::string& name) {
        std::ifstream input(std::string(base)+"/"+name+".pcm",std::ios::binary);
        SpeakerPcm pcm(64000);
        assert(input);
        input.read(reinterpret_cast<char*>(pcm.data()),pcm.size()*2);
        pcm.resize(input.gcount()/2);
        return pcm;
    };
    const auto key = model.extract(read_pcm("0-0"),1200);
    assert(!key.empty());
    for (bool known : {true,false}) {
        AssistantManager manager;
        start_dialog(manager, Caller, {{"Детский",key}});
        assert(manager.voice_model_ready());
        expected_note = known ? "CHILD_NOTE_ONLY" : "COMMON_NOTE_ONLY";
        auto pcm = read_pcm(known ? "0-3" : "1-3");
        while (!pcm.empty() && std::abs(pcm.back()) < 50) pcm.pop_back();
        assert(!pcm.empty());
        manager.feed_audio_16k(pcm.data(),pcm.size(),1000,20,true,1000,20,true);
        assert(manager.trigger_native_wake_session());
        until([&]{return packets>0;});
        assert(manager.dialog_listener() == (known ? "Детский" : "Общий"));
        assert(manager.child_restricted() == known);
        const auto status = manager.get_status_json();
        assert(status.get("voiceProfiles")->get("recognized")->as_str() == (known ? "Детский" : ""));
        if (known && std::getenv("OPENSTATION_SILERO_VAD_MODEL")) {
            assert(status.get("voiceProfiles")->get("naturalReady")->as_bool());
            until([&]{return playing && manager.state()==AssistantState::Speaking;});
            // Даем настоящему фоновому исполнителю время проверять фрагменты между кадрами.
            auto speak = [&](const std::string& phrase) {
                auto input = read_pcm(phrase);
                input.resize(input.size()+16000,0);
                for (size_t i=0; playing && i+320<=input.size(); i+=320) {
                    float energy=0;
                    for (size_t j=i;j<i+320;++j) energy+=float(input[j])*input[j];
                    const float rms=std::sqrt(energy/320);
                    manager.feed_audio_16k(input.data()+i,320,rms,20,true,rms,20,true);
                    std::this_thread::sleep_for(10ms);
                }
            };
            speak("1-6");
            assert(playing && manager.get_status_json().get("callerVoice")->get("rejected")->as_int()>0);
            speak("0-4");
            assert(!playing && connections == 1);
            assert(manager.get_status_json().get("smartBargeIn")->get("triggered")->as_int()==1);
        }
        manager.stop();
        assert(!manager.child_restricted() && manager.dialog_listener().empty());
        expected_note.clear();
    }
}

int main() {
    for (auto which : {Cold, Warm, DropBeforeAck, DropAfterPcm, DropAfterAck, WriteFail, AccountChanged, StaleTool}) run(which);
    test_topics();
    test_caller(false);
    test_caller(true);
    if (const auto* path = std::getenv("OS_TEST_SPEAKER_MODEL")) test_family(path);
}
