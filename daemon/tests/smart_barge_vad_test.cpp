#include "assistant/barge_onset_buffer.hpp"
#include "assistant/live_turn_policy.hpp"
#include "assistant/silero_barge_vad.hpp"

#include "onnxruntime_c_api.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <random>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kSampleRate = 16000;
constexpr size_t kFrameSamples = openstation::BargeOnsetWindow::kFrameSamples; // 320 (20 ms)

// Вычисляет среднеквадратичный уровень (RMS) 16-битного PCM-кадра.
float compute_rms(const int16_t* samples, size_t count) {
    if (!samples || count == 0) return 0.0f;
    double acc = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double v = static_cast<double>(samples[i]);
        acc += v * v;
    }
    return static_cast<float>(std::sqrt(acc / static_cast<double>(count)));
}

// Проверяет, что файл существует и не пустой.
bool file_non_empty(const std::string& path) {
    if (path.empty()) return false;
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && st.st_size > 0;
}

// Нормирует сигнал с плавающей точкой к целевому RMS и конвертирует в s16le.
std::vector<int16_t> normalize_to_rms(const std::vector<double>& src, double target_rms) {
    double sum_sq = 0.0;
    for (double v : src) sum_sq += v * v;
    const double cur_rms = src.empty() ? 0.0 : std::sqrt(sum_sq / static_cast<double>(src.size()));
    const double gain = (cur_rms > 1e-9) ? (target_rms / cur_rms) : 0.0;
    std::vector<int16_t> out(src.size(), 0);
    for (size_t i = 0; i < src.size(); ++i) {
        const double scaled = std::clamp(src[i] * gain, -32767.0, 32767.0);
        out[i] = static_cast<int16_t>(std::lround(scaled));
    }
    return out;
}

// Генерирует белый гауссовский шум заданной длительности (мс) и целевого RMS.
std::vector<int16_t> make_white_noise(int duration_ms, double target_rms, uint32_t seed) {
    const size_t n = static_cast<size_t>(duration_ms) * (kSampleRate / 1000);
    std::mt19937 rng(seed);
    std::normal_distribution<double> dist(0.0, 1.0);
    std::vector<double> buf(n);
    for (size_t i = 0; i < n; ++i) buf[i] = dist(rng);
    return normalize_to_rms(buf, target_rms);
}

// Генерирует чистый синусоидальный тон заданной частоты (Гц), длительности (мс) и RMS.
std::vector<int16_t> make_sine_tone(double freq_hz, int duration_ms, double target_rms) {
    const size_t n = static_cast<size_t>(duration_ms) * (kSampleRate / 1000);
    std::vector<double> buf(n);
    for (size_t i = 0; i < n; ++i) {
        buf[i] = std::sin(2.0 * kPi * freq_hz * static_cast<double>(i) / static_cast<double>(kSampleRate));
    }
    return normalize_to_rms(buf, target_rms);
}

// Синтезирует звон посуды: несколько коротких затухающих высокочастотных металлических ударов.
std::vector<int16_t> make_dishes_clink(int duration_ms) {
    const size_t n = static_cast<size_t>(duration_ms) * (kSampleRate / 1000);
    std::vector<double> buf(n, 0.0);
    const int strikes_ms[] = {40, 210, 420, 580};
    const double freqs[] = {2780.0, 4120.0, 5690.0, 6950.0};
    for (int s_ms : strikes_ms) {
        const size_t start = static_cast<size_t>(s_ms) * (kSampleRate / 1000);
        for (size_t i = start; i < n; ++i) {
            const double t = static_cast<double>(i - start) / static_cast<double>(kSampleRate);
            const double env = std::exp(-t * 38.0);
            if (env < 1e-4) break;
            double v = 0.0;
            for (double f : freqs) v += std::sin(2.0 * kPi * f * t);
            buf[i] += env * v;
        }
    }
    return normalize_to_rms(buf, 850.0);
}

// Синтезирует серию щелчков механической клавиатуры с широкополосными короткими импульсами.
std::vector<int16_t> make_keyboard_clicks(int duration_ms) {
    const size_t n = static_cast<size_t>(duration_ms) * (kSampleRate / 1000);
    std::mt19937 rng(2026);
    std::normal_distribution<double> dist(0.0, 1.0);
    std::vector<double> buf(n, 0.0);
    for (int hit_ms = 30; hit_ms < duration_ms - 40; hit_ms += 95) {
        const size_t start = static_cast<size_t>(hit_ms) * (kSampleRate / 1000);
        const size_t click_len = 140; // ~8.75 ms
        for (size_t j = 0; j < click_len && start + j < n; ++j) {
            const double t = static_cast<double>(j) / static_cast<double>(kSampleRate);
            const double env = std::exp(-t * 420.0);
            const double ring = std::sin(2.0 * kPi * 3600.0 * t) + 0.7 * dist(rng);
            buf[start + j] += env * ring;
        }
    }
    return normalize_to_rms(buf, 650.0);
}

// Читает сырой 16 кГц s16le моно PCM-файл в вектор сэмплов.
std::vector<int16_t> read_raw_pcm_s16le(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    in.seekg(0, std::ios::end);
    const std::streamoff bytes = in.tellg();
    if (bytes <= 0) return {};
    in.seekg(0, std::ios::beg);
    const size_t samples = static_cast<size_t>(bytes) / sizeof(int16_t);
    std::vector<int16_t> pcm(samples);
    in.read(reinterpret_cast<char*>(pcm.data()), static_cast<std::streamsize>(samples * sizeof(int16_t)));
    return pcm;
}

struct PipelineSummary {
    int triggers = 0;
    int trigger_frame = -1;
    int first_voiced_frame = -1;
    int noise_rejected = 0;
    float max_prob = 0.0f;
    bool onset_trimmed = false;
    std::vector<int16_t> triggered_onset;
};

// Прогоняет буфер PCM через связку SileroBargeVad + BargeInGate::feed_smart + BargeOnsetWindow.
PipelineSummary run_smart_pipeline(openstation::SileroBargeVad& vad,
                                   const std::vector<int16_t>& pcm,
                                   openstation::SmartBargeSensitivity sens,
                                   float noise_floor = 20.0f) {
    using namespace openstation;
    vad.reset_state();
    BargeInGate gate;
    BargeOnsetWindow onset(kFrameSamples * 20U);
    PipelineSummary summary{};

    int64_t now_ms = 0;
    const size_t total_frames = pcm.size() / kFrameSamples;
    for (size_t f = 0; f < total_frames; ++f, now_ms += 20) {
        const int16_t* frame = pcm.data() + f * kFrameSamples;
        const float rms = compute_rms(frame, kFrameSamples);
        if (onset.begin_frame(1, 1, now_ms, kFrameSamples)) {
            gate.reset();
            vad.reset_state();
        }
        SileroBargeVad::StepResult vad_step{};
        const bool energy_above = smart_barge_energy_above_threshold(rms, noise_floor, sens, rms, noise_floor);
        if (!gate.latched && (energy_above || gate.voiced_windows > 0)) {
            vad_step = vad.feed_pcm_16k(frame, kFrameSamples);
            if (vad_step.evaluated) {
                summary.max_prob = std::max(summary.max_prob, vad_step.prob);
            }
        }
        const auto res = gate.feed_smart(
            rms, noise_floor, true, true, true, true, sens,
            vad_step.evaluated, vad_step.prob, false, rms, noise_floor);
        if (summary.first_voiced_frame < 0 && gate.voiced_windows > 0) {
            summary.first_voiced_frame = static_cast<int>(f);
        }
        if (gate.frame_noise_rejected) ++summary.noise_rejected;
        if (gate.speech_frames == 0) vad.reset_state();

        if (res != BargeInGate::Result::Pass) {
            onset.observe(frame, kFrameSamples, gate.frame_candidate, gate.frame_echo_rejected, gate.speech_frames);
            if (gate.frame_noise_trim) {
                onset.trim_to_recent_frames(2);
            }
        } else {
            onset.clear_window();
        }
        if (res == BargeInGate::Result::TriggerBargeIn) {
            ++summary.triggers;
            if (summary.trigger_frame < 0) {
                summary.trigger_frame = static_cast<int>(f);
                summary.onset_trimmed = onset.trimmed();
                summary.triggered_onset = onset.take();
            }
        }
    }
    return summary;
}

// Возвращает непустое значение переменной среды или пустую строку.
std::string get_env_non_empty(const char* name) {
    const char* env = std::getenv(name);
    return (env && env[0] != '\0') ? std::string(env) : std::string();
}

// Проверяет, что открытый через dlopen дескриптор ORT экспортирует OrtGetApiBase и поддерживает API >= 17.
bool is_compatible_ort_handle(void* handle) {
    if (!handle) return false;
    using GetApiBaseFn = const OrtApiBase* (*)(void);
    void* sym = ::dlsym(handle, "OrtGetApiBase");
    if (!sym) return false;
    GetApiBaseFn get_base = nullptr;
    std::memcpy(&get_base, &sym, sizeof(get_base));
    const OrtApiBase* base = get_base ? get_base() : nullptr;
    return base != nullptr && base->GetApi != nullptr && base->GetApi(17) != nullptr;
}

// Ищет путь к файлу модели Silero VAD по стандартным локальным путям (автодетект).
std::string detect_default_model_path() {
    const char* defaults[] = {
        "/data/local/openstation/models/silero_vad.int8.onnx",
        "assets/alice/models/silero_vad.int8.onnx",
        "../assets/alice/models/silero_vad.int8.onnx",
        "../../assets/alice/models/silero_vad.int8.onnx"
    };
    for (const char* p : defaults) {
        if (file_non_empty(p)) return std::string(p);
    }
    return {};
}

// Ищет файл libonnxruntime.so в стандартных расположениях (без dlopen/dlclose).
std::string detect_default_ort_lib_path() {
    const char* defaults[] = {
        "/data/local/openstation/lib/libonnxruntime.so",
        "/opt/ms-playwright/firefox-1538/firefox/libonnxruntime.so"
    };
    for (const char* p : defaults) {
        if (file_non_empty(p)) return std::string(p);
    }
    return {};
}

} // namespace

int main() {
    using namespace openstation;

    // 1. Безопасная работа при отсутствующей модели / библиотеке (без падения и повторного dlopen).
    {
        SileroBargeVad missing;
        assert(!missing.is_loaded());
        assert(!missing.ensure_loaded("/nonexistent/silero_vad.int8.onnx", "/nonexistent/libonnxruntime.so"));
        assert(!missing.is_loaded());
        assert(!missing.last_error().empty());
        const std::string first_err = missing.last_error();
        // Повторный ensure_loaded запоминает неудачную попытку и не повторяет загрузку.
        assert(!missing.ensure_loaded("/nonexistent/other.onnx", "/nonexistent/other.so"));
        assert(missing.last_error() == first_err);
        std::vector<int16_t> zeros(kFrameSamples, 0);
        const auto step = missing.feed_pcm_16k(zeros.data(), zeros.size());
        assert(!step.evaluated && step.prob == 0.0f);
        missing.reset_state();
        missing.unload();
        assert(!missing.is_loaded() && missing.last_error().empty());
    }

    const std::string env_model = get_env_non_empty("OPENSTATION_SILERO_VAD_MODEL");
    const std::string env_ort = get_env_non_empty("OPENSTATION_ORT_LIB");
    const bool explicit_env = !env_model.empty() || !env_ort.empty();

    const std::string model_path = env_model.empty() ? detect_default_model_path() : env_model;
    if (!explicit_env && model_path.empty()) {
        std::printf("SMART_BARGE_VAD_TEST_MISSING_ONLY_OK (model not provided)\n");
        return 0;
    }

    const std::string ort_lib_path = env_ort.empty() ? detect_default_ort_lib_path() : env_ort;
    void* probed_system_ort = nullptr;
    if (!explicit_env && ort_lib_path.empty()) {
        probed_system_ort = ::dlopen("libonnxruntime.so", RTLD_NOW | RTLD_LOCAL);
        if (!probed_system_ort || !is_compatible_ort_handle(probed_system_ort)) {
            if (probed_system_ort) {
                ::dlclose(probed_system_ort);
            }
            std::printf("SMART_BARGE_VAD_TEST_MISSING_ONLY_OK (ort library not available)\n");
            return 0;
        }
    }

    // 2. Загрузка реальной модели Silero VAD и проверка move-семантики (как в prepare_smart_barge_vad).
    SileroBargeVad loaded;
    const bool ok = loaded.ensure_loaded(model_path, ort_lib_path);
    if (probed_system_ort) {
        // Освобождаем временную ссылку после ensure_loaded, чтобы не выгружать .so до создания OrtEnv.
        ::dlclose(probed_system_ort);
        probed_system_ort = nullptr;
    }
    if (!ok) {
        std::fprintf(stderr, "SileroBargeVad failed to load model=%s ort=%s err=%s\n",
                     model_path.c_str(), ort_lib_path.c_str(), loaded.last_error().c_str());
        assert(false);
    }
    assert(loaded.is_loaded());
    SileroBargeVad vad = std::move(loaded);
    assert(vad.is_loaded());
    assert(!loaded.is_loaded());

    // 3. Проверка нулевых ложных срабатываний на шумах для всех трёх уровней чувствительности.
    struct NoiseCase {
        const char* name;
        std::vector<int16_t> pcm;
        bool expect_noise_rejected;
    };
    const std::vector<NoiseCase> noise_cases = {
        {"white_300ms_rms130", make_white_noise(300, 130.0, 101), true},
        {"white_2000ms_rms130", make_white_noise(2000, 130.0, 102), true},
        {"white_300ms_rms1500", make_white_noise(300, 1500.0, 103), true},
        {"white_2000ms_rms1500", make_white_noise(2000, 1500.0, 104), true},
        {"tone_400hz_500ms", make_sine_tone(400.0, 500, 1200.0), true},
        {"dishes_clink", make_dishes_clink(760), false},
        {"keyboard_clicks", make_keyboard_clicks(900), false},
    };
    const SmartBargeSensitivity sensitivities[] = {
        SmartBargeSensitivity::Low,
        SmartBargeSensitivity::Medium,
        SmartBargeSensitivity::High,
    };
    const char* sens_names[] = {"low", "medium", "high"};

    for (const auto& nc : noise_cases) {
        for (size_t s = 0; s < 3; ++s) {
            const auto res = run_smart_pipeline(vad, nc.pcm, sensitivities[s], 20.0f);
            std::printf("[noise] case=%-20s sens=%-6s triggers=%d max_prob=%.4f rejected=%d\n",
                        nc.name, sens_names[s], res.triggers, res.max_prob, res.noise_rejected);
            assert(res.triggers == 0);
            if (nc.expect_noise_rejected) {
                assert(res.noise_rejected >= 1);
            }
        }
    }

    // 4. Проверка на реальной/синтезированной русской речи 16 кГц s16le моно (если задан путь).
    if (const char* speech_env = std::getenv("OPENSTATION_TEST_SPEECH_PCM"); speech_env && speech_env[0] != '\0') {
        const auto speech_pcm = read_raw_pcm_s16le(speech_env);
        assert(speech_pcm.size() >= kFrameSamples * 20U);

        // 4a. Чистая речь: срабатывание TriggerBargeIn и побитовая сохранность первого речевого кадра.
        int trigger_frames[3] = {-1, -1, -1};
        for (size_t s = 0; s < 3; ++s) {
            const auto sens = sensitivities[s];
            const auto params = smart_barge_params(sens);
            const auto res = run_smart_pipeline(vad, speech_pcm, sens, 20.0f);
            std::printf("[speech] sens=%-6s triggers=%d first_voiced=%d trigger_frame=%d onset_ms=%zu trimmed=%d max_prob=%.4f\n",
                        sens_names[s], res.triggers, res.first_voiced_frame, res.trigger_frame,
                        res.triggered_onset.size() / 16, res.onset_trimmed ? 1 : 0, res.max_prob);
            assert(res.triggers == 1);
            assert(res.first_voiced_frame >= 0 && res.trigger_frame >= res.first_voiced_frame);
            assert(!res.onset_trimmed);
            assert(res.triggered_onset.size() >= static_cast<size_t>(params.min_speech_frames) * kFrameSamples);
            trigger_frames[s] = res.trigger_frame;

            // Весь сохранённый onset-буфер должен быть точным непрерывным срезом исходной речи,
            // оканчивающимся на trigger_frame и включающим начало речи до первого вокализованного окна.
            assert(res.triggered_onset.size() % kFrameSamples == 0);
            const size_t onset_frames = res.triggered_onset.size() / kFrameSamples;
            const size_t end_frame = static_cast<size_t>(res.trigger_frame) + 1U;
            assert(end_frame >= onset_frames);
            const size_t start_frame = end_frame - onset_frames;
            assert(start_frame < static_cast<size_t>(res.first_voiced_frame));
            const auto* expected_begin = speech_pcm.data() + start_frame * kFrameSamples;
            assert(std::equal(res.triggered_onset.begin(), res.triggered_onset.end(), expected_begin));
        }
        // High должен срабатывать не позже Medium, а Medium не позже Low.
        assert(trigger_frames[2] <= trigger_frames[1]);
        assert(trigger_frames[1] <= trigger_frames[0]);

        // 4b. Белый шум 200 мс (RMS 130), сразу переходящий в речь: шум отсечён, начало речи сохранено.
        std::vector<int16_t> noise_then_speech = make_white_noise(200, 130.0, 777);
        const size_t noise_samples = noise_then_speech.size();
        noise_then_speech.insert(noise_then_speech.end(), speech_pcm.begin(), speech_pcm.end());
        for (size_t s = 0; s < 3; ++s) {
            const auto sens = sensitivities[s];
            const auto res = run_smart_pipeline(vad, noise_then_speech, sens, 20.0f);
            std::printf("[noise+speech] sens=%-6s triggers=%d first_voiced=%d trigger_frame=%d onset_ms=%zu rejected=%d max_prob=%.4f\n",
                        sens_names[s], res.triggers, res.first_voiced_frame, res.trigger_frame,
                        res.triggered_onset.size() / 16, res.noise_rejected, res.max_prob);
            assert(res.triggers == 1);
            assert(res.trigger_frame >= static_cast<int>(noise_samples / kFrameSamples));
            assert(res.first_voiced_frame >= static_cast<int>(noise_samples / kFrameSamples));
            assert(res.noise_rejected >= 1);
            assert(!res.onset_trimmed);
            assert(res.triggered_onset.size() % kFrameSamples == 0);
            const size_t onset_frames = res.triggered_onset.size() / kFrameSamples;
            const size_t end_frame = static_cast<size_t>(res.trigger_frame) + 1U;
            assert(end_frame >= onset_frames);
            const size_t start_frame = end_frame - onset_frames;
            assert(start_frame < static_cast<size_t>(res.first_voiced_frame));
            const auto* expected_begin = noise_then_speech.data() + start_frame * kFrameSamples;
            assert(std::equal(res.triggered_onset.begin(), res.triggered_onset.end(), expected_begin));
        }
    }

    // 5. Проверка reload() и корректного освобождения ресурсов под ASan/LSan.
    assert(vad.reload(model_path, ort_lib_path));
    assert(vad.is_loaded());
    vad.unload();
    assert(!vad.is_loaded());

    std::printf("SMART_BARGE_VAD_TEST_OK\n");
    return 0;
}
