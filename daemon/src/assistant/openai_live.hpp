#pragma once

#include "config.hpp"
#include "utils/json_min.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace openstation {
class TlsWsClient;

namespace openai_live {

constexpr const char* kModel = "gpt-live-1.2";
constexpr const char* kPath = "/v1/live/sessions";
constexpr int kRate = 16000;
constexpr const char* kOAuthError = "Станция пока не поддерживает GPT-Live-1.2 через ChatGPT OAuth. Выберите Realtime или отдельно настройте платный OpenAI API.";

// Не учитываем сохранённую модель API, пока активен другой способ подключения.
inline bool selected(const AssistantConfig& cfg) {
    return cfg.mode == "openai" && cfg.openai_model == kModel;
}

// Старый мастер проверяет ключ автоматически. Только явная проверка в веб-панели создаёт Live-сессию.
inline bool probe_confirmed(const json::Value& request) {
    const auto* provider = request.get("provider");
    const auto* model = request.get("openaiModel");
    const auto* confirm = request.get("confirmLive");
    return provider && provider->as_str() == "openai" && model && model->as_str() == kModel &&
           confirm && confirm->is_bool() && confirm->as_bool();
}

// Останавливаем старый поток при переключении протокола или изменении допуска к микрофону.
inline bool settings_changed(const AssistantConfig& a, const AssistantConfig& b) {
    return selected(a) != selected(b) || (selected(a) &&
        (a.openai_api_key != b.openai_api_key || a.voice_barge_in_mode != b.voice_barge_in_mode ||
         a.voice_barge_in_sensitivity != b.voice_barge_in_sensitivity || a.echo_guard != b.echo_guard ||
         a.caller_voice_lock != b.caller_voice_lock));
}

// Вместо запрещённого ввода отправляем тишину той же длины. MUTE останавливает всю сессию.
inline bool allow_input(const AssistantConfig& cfg, bool playback, bool vqe_input, bool echo_detected,
                        bool smart_speech_latched = false) {
    return !playback || (vqe_input && !(cfg.echo_guard && echo_detected) &&
        (cfg.full_voice_barge_in() || (cfg.smart_voice_barge_in() && smart_speech_latched)));
}

struct Audio {
    std::function<void(bool speaking)> set_speaking;
    std::function<void(std::vector<int16_t>&)> take_input;
    std::function<void(const int16_t*, size_t)> play;
    std::function<bool()> playing;
    std::function<int64_t()> last_speech_ms;
    std::function<bool()> cancelled;
};

struct Result {
    std::string error;
    bool finalized = false;
    int64_t ready_ms = -1;
    int64_t first_audio_ms = -1;
    double usage_seconds = -1;
};

// Сокет уже подключён. Без Audio проверяем только запуск и закрытие, не читая микрофон.
Result run(TlsWsClient& ws, const AssistantConfig& cfg, int64_t (*now_ms)(), const Audio* audio);

} // namespace openai_live
} // namespace openstation
