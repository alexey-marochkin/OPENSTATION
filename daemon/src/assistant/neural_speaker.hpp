#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace openstation {

using VoiceVector = std::vector<float>;
using VoiceKeys = std::map<std::string, VoiceVector>;
using SpeakerPcm = std::vector<int16_t>;

// Вход — только моно PCM16 16 кГц с микрофона станции. Векторы никогда не входят в публичный JSON.
class SpeakerModel {
public:
    SpeakerModel();
    ~SpeakerModel();
    bool load(const std::string& model, const std::string& libs);
    bool ready() const { return ready_.load(); }
    VoiceVector extract(const SpeakerPcm& pcm, int min_speech_ms) const;
private:
    struct Api;
    mutable std::mutex mu_;
    std::unique_ptr<Api> api_;
    std::atomic<bool> ready_{false};
};

// Нормированные векторы сравниваются по косинусу. При близких кандидатах не выбираем ни одного.
float voice_similarity(const VoiceVector& a, const VoiceVector& b);
std::string identify_voice(const VoiceKeys& keys, const VoiceVector& sample);

// Состояние явно запрошенной записи образца. Ввод в это время изолирован от обычного диалога.
class VoiceEnrollment {
public:
    struct Result { int status; std::string error; int count; VoiceVector key; uint64_t ticket; };
    bool recording() const { return recording_.load(); }
    void cancel();
    void expire();
    int samples(const std::string& name) const;
    bool capture(const int16_t* pcm, size_t count);
    uint64_t begin(const std::string& name, int step);
    Result finish(const SpeakerModel& model, uint64_t ticket);
    bool consume(uint64_t ticket);
private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    using Clock = std::chrono::steady_clock;
    Clock::time_point deadline_{};
    std::atomic<bool> recording_{false};
    bool computing_ = false;
    uint64_t generation_ = 0;
    std::string listener_;
    std::vector<VoiceVector> samples_;
    SpeakerPcm pcm_;
};

// Одна привязка на диалог. Inference идёт в отдельном потоке, не в callback аудиодрайвера.
class NeuralSpeaker {
public:
    explicit NeuralSpeaker(const SpeakerModel& model) : model_(model) {}
    ~NeuralSpeaker();
    bool start(const VoiceVector& wake, const VoiceKeys& keys, const std::string& listener);
    bool matches(const SpeakerPcm& pcm) const;
    bool matches_key(const VoiceVector& key) const;
    void reset();
    void reset_segment();
    bool active() const { return active_.load(); }
    bool pending() const;
    uint64_t rejected() const { return rejected_.load(); }
    // Возвращает только уже проверенное окно. Непроверенные отсчёты не покидают модуль.
    SpeakerPcm feed(const int16_t* pcm, size_t n, bool speech, bool reply, bool vad_speech);
private:
    struct Window {
        SpeakerPcm pcm;
        size_t voiced = 0, trailing = 0, speech_windows = 0;
        uint64_t epoch = 0;
    };
    void clear_locked();
    void run();
    const SpeakerModel& model_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    std::atomic<bool> active_{false};
    std::atomic<uint64_t> rejected_{0};
    bool stopping_ = false, reply_ = false;
    uint64_t epoch_ = 1, processing_ = 0;
    VoiceVector anchor_, profile_, adapted_;
    std::vector<VoiceVector> others_;
    bool closer_to_other(const VoiceVector& sample) const;
    Window current_;
    std::deque<Window> jobs_;
    std::deque<SpeakerPcm> accepted_;
};
} // namespace openstation
