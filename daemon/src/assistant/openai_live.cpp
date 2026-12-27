#include "assistant/openai_live.hpp"
#include "assistant/tls_ws_client.hpp"
#include "utils/base64.hpp"
#include "utils/json_min.hpp"

#include <algorithm>
#include <cstring>

namespace openstation::openai_live {
namespace {
using json::Value;

// В Live первым пишет клиент. Не включаем хранение записи, инструменты или платный Responses-бэкенд.
std::string start_frame(const AssistantConfig& cfg) {
    Value event = Value::make_obj();
    event["type"] = Value::make_str("session.start");
    auto& session = event["session"];
    session["model"] = Value::make_str(kModel);
    session["store"] = Value::make_bool(false);
    session["audio"]["format"]["type"] = Value::make_str("audio/pcm");
    session["audio"]["format"]["rate"] = Value::make_int(kRate);
    session["audio"]["output"]["voice"] = Value::make_str(cfg.openai_voice);
    session["delegation"]["type"] = Value::make_str("client");
    session["instructions"] = Value::make_str(
        "Говори по-русски, кратко. Дождись вопроса. Если собеседник уточняет вопрос во время ответа, "
        "уступи ему слово и учти уточнение. Инструменты, поиск и управление устройствами недоступны. "
        "Не утверждай, что выполнил действие.");
    return event.dump(-1);
}

// У Live один формат в обе стороны: PCM16LE моно, без WAV, commit и response.create.
std::string audio_frame(const int16_t* samples, size_t count) {
    Value event = Value::make_obj();
    event["type"] = Value::make_str("session.input_audio.append");
    event["audio"] = Value::make_str(b64::encode(reinterpret_cast<const uint8_t*>(samples), count * 2));
    return event.dump(-1);
}

// Декодер проекта допускает мусор и неполные группы. Повреждённые пакеты в динамик не передаём.
bool decode_audio(const Value* delta, std::vector<int16_t>& pcm) {
    if (!delta || !delta->is_str()) return false;
    const auto& text = delta->str_val;
    if (text.empty() || text.size() % 4 != 0) return false;
    const auto bytes = b64::decode(text);
    if (bytes.empty() || bytes.size() % 2 || b64::encode(bytes.data(), bytes.size()) != text) return false;
    pcm.resize(bytes.size() / 2);
    std::memcpy(pcm.data(), bytes.data(), bytes.size());
    return true;
}

// Не переносим сообщение сервера, токены или фрагменты разговора в журнал и интерфейс.
const char* error_text(const Value& error) {
    const auto code = error.get("code") ? error.get("code")->as_str() : "";
    if (code == "model_not_found" || code == "invalid_model") return "GPT-Live-1.2 недоступен для этого проекта OpenAI";
    if (code == "invalid_api_key") return "Проверьте ключ OpenAI API";
    if (code == "insufficient_quota") return "Недостаточно средств или исчерпана квота OpenAI API";
    if (code == "rate_limit_exceeded") return "Превышен лимит запросов OpenAI Live";
    if (code == "invalid_voice") return "Голос недоступен в GPT-Live-1.2. Выберите Marin";
    return "OpenAI Live отклонил запрос. Проверьте доступ к GPT-Live-1.2 и выбранный голос";
}
} // namespace

// Один поток владеет сокетом. Чтение не останавливает отправку микрофона даже во время ответа.
Result run(TlsWsClient& ws, const AssistantConfig& cfg, int64_t (*now_ms)(), const Audio* audio) {
    Result result;
    const auto cancelled = [&] { return audio && audio->cancelled(); };
    if (cancelled()) return result;
    if (!selected(cfg)) {
        result.error = "Для GPT-Live-1.2 выберите режим OpenAI API";
        return result;
    }
    const auto start = now_ms();
    if (!ws.send_text(start_frame(cfg))) {
        result.error = "Не удалось запустить OpenAI Live";
        return result;
    }

    int64_t ready_at = -1, close_at = -1;
    int64_t idle_since = start, last_sound = -1, next_packet = start;
    int64_t last_input = -1;
    bool speaking = false, after_reply = false;
    std::vector<int16_t> input, output;
    size_t pos = 0;
    while (!cancelled()) {
        const auto now = now_ms();
        if (close_at >= 0) {
            if (now - close_at >= 1500) break;
        } else if (ready_at < 0) {
            if (now - start >= 5000) {
                result.error = "Таймаут OpenAI Live: нет session.started";
                break;
            }
        } else {
            bool done = !audio || now - ready_at >= cfg.max_session_sec * 1000LL;
            if (!done) {
                last_input = std::max(last_input, audio->last_speech_ms());
                // Нет output_audio.done: отличаем паузу в потоке от окончания воспроизведения.
                if (speaking && now - last_sound >= 450 && !audio->playing()) {
                    speaking = false;
                    audio->set_speaking(false);
                    // Уточнение поверх конца ответа — уже начавшаяся реплика, даже при followUpSec=0.
                    after_reply = last_input <= last_sound;
                    idle_since = now;
                }
                if (last_input > idle_since) {
                    idle_since = last_input;
                    after_reply = false;
                }
                const int wait_sec = after_reply ? cfg.follow_up_sec : 8;
                done = !speaking && now - idle_since >= wait_sec * 1000LL;
            }
            if (done) {
                if (!ws.send_text(R"({"type":"session.close"})")) break;
                close_at = now;
            } else if (now >= next_packet) {
                // Не задерживаем поток навсегда на длительность подключения. Уже записанный PCM
                // догоняет микрофон пакетами по 50 мс, с чтением сокета между отправками.
                if (pos == input.size()) {
                    input.clear();
                    audio->take_input(input);
                    pos = 0;
                }
                if (pos < input.size()) {
                    const size_t count = std::min<size_t>(input.size() - pos, kRate / 20);
                    if (cancelled()) break;
                    if (!ws.send_text(audio_frame(input.data() + pos, count))) {
                        result.error = "Не удалось отправить звук в OpenAI Live";
                        break;
                    }
                    pos += count;
                    const auto period = static_cast<int64_t>(count * 1000 / kRate);
                    next_packet = input.size() - pos >= kRate / 10 ? now + 10 : std::max(next_packet, now - 10) + period;
                }
            }
        }

        WsFrame frame;
        std::string err;
        const auto status = ws.recv_frame(frame, 10, err);
        if (status == WsRecvStatus::Timeout) continue;
        if (status != WsRecvStatus::Frame) break;
        Value event;
        if (frame.opcode != 1 || !json::Parser::parse(frame.payload, event) || !event.get("type")) {
            result.error = "Некорректное событие OpenAI Live";
            break;
        }
        const auto type = event.get("type")->as_str();
        if (type == "session.closed" || type == "session.usage.updated") {
            if (const auto* usage = event.get("usage"); usage && usage->get("seconds"))
                result.usage_seconds = usage->get("seconds")->as_double(-1);
            if (type == "session.closed") {
                result.finalized = true;
                const auto reason = event.get("reason") ? event.get("reason")->as_str() : "";
                if (close_at < 0 || reason != "close_requested")
                    result.error = reason == "content" ? "OpenAI Live остановил диалог по правилам безопасности"
                                                       : "OpenAI Live досрочно завершил диалог";
                break;
            }
        } else if (type == "error") {
            result.error = error_text(event.get("error") ? *event.get("error") : event);
            break;
        } else if (close_at >= 0 || cancelled()) {
            continue;
        } else if (type == "session.started" && ready_at < 0) {
            const auto* session = event.get("session");
            if (!session || !session->get("model") || session->get("model")->as_str() != kModel) {
                result.error = "OpenAI не подтвердил модель GPT-Live-1.2. Микрофон не передавался";
                break;
            }
            idle_since = next_packet = ready_at = now_ms();
            result.ready_ms = ready_at - start;
            if (audio) audio->set_speaking(false);
        } else if (ready_at >= 0 && audio && type == "session.output_audio.delta") {
            if (!decode_audio(event.get("delta"), output)) {
                result.error = "OpenAI Live: повреждён пакет PCM16";
                break;
            }
            const auto received = now_ms();
            if (result.first_audio_ms < 0) result.first_audio_ms = received - start;
            // Цифровая тишина не должна удерживать микрофон открытым до maxSessionSec.
            const bool audible = std::any_of(output.begin(), output.end(), [](int16_t s) { return s < -32 || s > 32; });
            if (audible) {
                last_sound = received;
                if (!speaking) audio->set_speaking(true);
                speaking = true;
            }
            if (speaking && !cancelled() && received - last_sound < 200) audio->play(output.data(), output.size());
        } else if (ready_at >= 0 && audio && type == "session.input_transcript.delta") {
            if (const auto* delta = event.get("delta"); delta && !delta->str_val.empty()) last_input = now_ms();
        } else if (ready_at >= 0 && audio && type == "session.delegation.created") {
            const auto* task = event.get("delegation");
            if (!task || !task->get("target") || task->get("target")->as_str() != "client" || !task->get("id")) continue;
            Value reply = Value::make_obj();
            reply["type"] = Value::make_str("session.commentary.append");
            reply["delegation_id"] = *task->get("id");
            reply["content"] = Value::make_str("В этом режиме внешние действия недоступны. Ничего не выполнено.");
            if (!ws.send_text(reply.dump(-1))) break;
        }
    }
    if (!result.finalized && result.error.empty() && !cancelled())
        result.error = close_at >= 0 ? "OpenAI Live не подтвердил завершение сессии" : "Соединение с OpenAI Live прервано";
    return result;
}

} // namespace openstation::openai_live
