#include "assistant/neural_speaker.hpp"
#include "sherpa_onnx/c-api.h"
#include <mbedtls/sha256.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <dlfcn.h>
#include <numeric>
#include <type_traits>

namespace openstation {
namespace {
constexpr size_t kDim = 512;
constexpr size_t kSample = 4 * 16000;
constexpr char kDigest[] = "00eddc01af58afef93d870df1138e41711619b4b7c1c505b48106ee003daa833";

// Проверяем именно те веса, с которыми совместимы зарегистрированные образцы.
bool valid_model(const std::string& path) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    bool ok = mbedtls_sha256_starts(&ctx, 0) == 0;
    std::array<unsigned char, 16384> buf;
    size_t size = 0;
    while (ok) {
        size_t n = std::fread(buf.data(), 1, buf.size(), file);
        if (!n) break;
        size += n;
        ok = size <= 29281675 && mbedtls_sha256_update(&ctx, buf.data(), n) == 0;
    }
    unsigned char hash[32]{};
    ok = ok && size == 29281675 && !std::ferror(file) && mbedtls_sha256_finish(&ctx, hash) == 0;
    std::fclose(file);
    mbedtls_sha256_free(&ctx);
    char hex[65]{};
    for (size_t i = 0; i < 32; ++i) std::snprintf(hex + 2*i, 3, "%02x", hash[i]);
    return ok && std::string(hex) == kDigest;
}

// Нулевая длина или нечисловые коэффициенты означают отказ, а не неуверенное совпадение.
VoiceVector normalized(VoiceVector v) {
    const double norm = std::sqrt(std::inner_product(v.begin(), v.end(), v.begin(), 0.0));
    if (!std::isfinite(norm) || norm < 1e-6) return {};
    for (float& x : v) x = static_cast<float>(x / norm);
    return v;
}
} // namespace

struct SpeakerModel::Api {
    void* ort = nullptr;
    void* lib = nullptr;
    const SherpaOnnxSpeakerEmbeddingExtractor* extractor = nullptr;
    decltype(&SherpaOnnxCreateSpeakerEmbeddingExtractor) create = nullptr;
    decltype(&SherpaOnnxDestroySpeakerEmbeddingExtractor) destroy = nullptr;
    decltype(&SherpaOnnxSpeakerEmbeddingExtractorDim) dimension = nullptr;
    decltype(&SherpaOnnxSpeakerEmbeddingExtractorCreateStream) stream = nullptr;
    decltype(&SherpaOnnxOnlineStreamAcceptWaveform) accept = nullptr;
    decltype(&SherpaOnnxOnlineStreamInputFinished) finish = nullptr;
    decltype(&SherpaOnnxSpeakerEmbeddingExtractorIsReady) ready = nullptr;
    decltype(&SherpaOnnxSpeakerEmbeddingExtractorComputeEmbedding) compute = nullptr;
    decltype(&SherpaOnnxSpeakerEmbeddingExtractorDestroyEmbedding) free_vector = nullptr;
    decltype(&SherpaOnnxDestroyOnlineStream) free_stream = nullptr;
    ~Api() {
        if (extractor) destroy(extractor);
        if (lib) dlclose(lib);
        if (ort) dlclose(ort);
    }
};
SpeakerModel::SpeakerModel() = default;
SpeakerModel::~SpeakerModel() = default;

// Динамическая загрузка не требует изменения поставляемых библиотек или подключения к сети.
bool SpeakerModel::load(const std::string& model, const std::string& libs) {
    std::lock_guard<std::mutex> lock(mu_);
    if (ready_) return true;
    if (model.empty() || !valid_model(model)) return false;
    auto api = std::make_unique<Api>();
    api->ort = dlopen((libs + "/libonnxruntime.so").c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!api->ort) return false;
    api->lib = dlopen((libs + "/libsherpa-onnx-c-api.so").c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!api->lib) return false;
    auto resolve = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::decay_t<decltype(fn)>>(dlsym(api->lib, name));
        return fn != nullptr;
    };
    if (!resolve(api->create, "SherpaOnnxCreateSpeakerEmbeddingExtractor") ||
        !resolve(api->destroy, "SherpaOnnxDestroySpeakerEmbeddingExtractor") ||
        !resolve(api->dimension, "SherpaOnnxSpeakerEmbeddingExtractorDim") ||
        !resolve(api->stream, "SherpaOnnxSpeakerEmbeddingExtractorCreateStream") ||
        !resolve(api->accept, "SherpaOnnxOnlineStreamAcceptWaveform") ||
        !resolve(api->finish, "SherpaOnnxOnlineStreamInputFinished") ||
        !resolve(api->ready, "SherpaOnnxSpeakerEmbeddingExtractorIsReady") ||
        !resolve(api->compute, "SherpaOnnxSpeakerEmbeddingExtractorComputeEmbedding") ||
        !resolve(api->free_vector, "SherpaOnnxSpeakerEmbeddingExtractorDestroyEmbedding") ||
        !resolve(api->free_stream, "SherpaOnnxDestroyOnlineStream")) return false;
    SherpaOnnxSpeakerEmbeddingExtractorConfig cfg{};
    cfg.model = model.c_str(); cfg.num_threads = 1; cfg.provider = "cpu";
    api->extractor = api->create(&cfg);
    if (!api->extractor || api->dimension(api->extractor) != static_cast<int>(kDim)) return false;
    api_ = std::move(api);
    ready_ = true;
    return true;
}

// Срезаем тишину, отбрасываем перегрузку и недостаточно длинную речь до вызова CAM++.
VoiceVector SpeakerModel::extract(const SpeakerPcm& pcm, int min_speech_ms) const {
    if (!ready_ || pcm.size() > kSample || pcm.size() < 3200) return {};
    size_t first = pcm.size(), last = 0, voiced = 0, clipped = 0;
    for (size_t i = 0; i + 320 <= pcm.size(); i += 320) {
        double energy = 0, sum = 0;
        int changes = 0;
        for (size_t j = i; j < i + 320; ++j) {
            const int v = pcm[j];
            energy += static_cast<double>(v)*v;
            sum += v;
            if (std::abs(v) >= 32760) ++clipped;
            if (j > i && (v < 0) != (pcm[j-1] < 0)) ++changes;
        }
        if (energy - sum*sum/320 < 320*80*80 || changes > 120 || changes < 2) continue;
        first = std::min(first, i); last = i+320; voiced += 320;
    }
    if (!last || voiced < static_cast<size_t>(min_speech_ms)*16 || clipped > pcm.size()/20) return {};
    first = first > 640 ? first-640 : 0;
    last = std::min(pcm.size(), last+640);
    std::vector<float> input(last-first);
    for (size_t i = first; i < last; ++i) input[i-first] = pcm[i]/32768.0f;
    std::lock_guard<std::mutex> lock(mu_);
    auto& a = *api_;
    auto* stream = a.stream(a.extractor);
    if (!stream) return {};
    a.accept(stream, 16000, input.data(), static_cast<int>(input.size()));
    a.finish(stream);
    const float* vector = a.ready(a.extractor, stream) ? a.compute(a.extractor, stream) : nullptr;
    VoiceVector result;
    if (vector) {
        result.assign(vector, vector + kDim);
        a.free_vector(vector);
    }
    a.free_stream(stream);
    return normalized(std::move(result));
}

float voice_similarity(const VoiceVector& a, const VoiceVector& b) {
    if (a.size() != kDim || b.size() != kDim) return -1;
    const float score = std::inner_product(a.begin(), a.end(), b.begin(), 0.0f);
    return std::isfinite(score) ? score : -1;
}

std::string identify_voice(const VoiceKeys& keys, const VoiceVector& sample) {
    float best = -1, second = -1;
    std::string name;
    for (const auto& entry : keys) {
        const float score = voice_similarity(entry.second, sample);
        if (score > best) { second = best; best = score; name = entry.first; }
        else second = std::max(second, score);
    }
    return best >= 0.53f && best - second >= 0.10f ? name : std::string();
}

void VoiceEnrollment::cancel() {
    std::lock_guard<std::mutex> lock(mu_);
    ++generation_;
    recording_ = false;
    samples_.clear(); listener_.clear(); SpeakerPcm{}.swap(pcm_);
    cv_.notify_all();
}

// Очищаем промежуточные векторы даже если браузер закрылся без команды отмены.
void VoiceEnrollment::expire() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!recording_ && !samples_.empty() && Clock::now() >= deadline_) {
        ++generation_; samples_.clear(); listener_.clear();
    }
}

int VoiceEnrollment::samples(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mu_);
    return listener_ == name && Clock::now() < deadline_ ? static_cast<int>(samples_.size()) : 0;
}

uint64_t VoiceEnrollment::begin(const std::string& name, int step) {
    std::lock_guard<std::mutex> lock(mu_);
    if (recording_ || name.empty() || name == "Общий" || step < 0 || step > 2) return false;
    if (name != listener_ || Clock::now() >= deadline_) samples_.clear();
    if (static_cast<int>(samples_.size()) != step) return false;
    ++generation_;
    listener_ = name;
    pcm_.clear(); pcm_.reserve(kSample);
    deadline_ = Clock::now() + std::chrono::seconds(60);
    computing_ = false;
    recording_ = true;
    return generation_;
}

bool VoiceEnrollment::capture(const int16_t* pcm, size_t count) {
    if (!recording_) return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (recording_ && !computing_ && pcm && count && pcm_.size() < kSample) {
        pcm_.insert(pcm_.end(), pcm, pcm + std::min(count, kSample-pcm_.size()));
        if (pcm_.size() == kSample) cv_.notify_one();
    }
    return true;
}

// Ожидает микрофон в HTTP-потоке. Отмена или MUTE делают даже уже вычисленный ответ недействительным.
VoiceEnrollment::Result VoiceEnrollment::finish(const SpeakerModel& model, uint64_t ticket) {
    std::unique_lock<std::mutex> lock(mu_);
    auto cancelled = [&]{ return ticket != generation_ || !recording_; };
    if (!cv_.wait_for(lock, std::chrono::seconds(6), [&]{ return cancelled() || pcm_.size() == kSample; })) {
        recording_ = false; SpeakerPcm{}.swap(pcm_);
        return {503, "Нет сигнала от микрофона станции", 0, {}, ticket};
    }
    if (cancelled()) return {409, "Запись отменена", 0, {}, ticket};
    computing_ = true;
    SpeakerPcm audio = std::move(pcm_);
    lock.unlock();
    auto key = model.extract(audio, 1200);
    lock.lock();
    if (cancelled()) return {409, "Запись отменена", 0, {}, ticket};
    recording_ = false;
    SpeakerPcm{}.swap(pcm_);
    const int count = static_cast<int>(samples_.size());
    if (key.empty()) return {400, "Нужно больше чистой речи. Произнесите фразу ещё раз", count, {}, ticket};
    for (const auto& previous : samples_)
        if (voice_similarity(previous, key) < 0.48f)
            return {400, "Голос отличается от предыдущей записи. Повторите фразу в тишине", count, {}, ticket};
    deadline_ = Clock::now() + std::chrono::seconds(60);
    if (count < 2) {
        samples_.push_back(std::move(key));
        return {200, {}, count+1, {}, ticket};
    }
    for (const auto& previous : samples_)
        for (size_t i = 0; i < key.size(); ++i) key[i] += previous[i];
    return {200, {}, 3, normalized(std::move(key)), ticket};
}

bool VoiceEnrollment::consume(uint64_t ticket) {
    std::lock_guard<std::mutex> lock(mu_);
    if (ticket != generation_ || recording_ || samples_.size() != 2 || Clock::now() >= deadline_) return false;
    ++generation_; samples_.clear(); listener_.clear();
    return true;
}

NeuralSpeaker::~NeuralSpeaker() {
    { std::lock_guard<std::mutex> lock(mu_); stopping_ = true; cv_.notify_one(); }
    if (worker_.joinable()) worker_.join();
}

void NeuralSpeaker::clear_locked() {
    ++epoch_; current_ = {}; jobs_.clear(); accepted_.clear();
}

void NeuralSpeaker::reset_segment() {
    std::lock_guard<std::mutex> lock(mu_);
    clear_locked();
}

void NeuralSpeaker::reset() {
    std::lock_guard<std::mutex> lock(mu_);
    active_ = false; clear_locked();
    anchor_ = {}; adapted_ = {}; profile_ = {}; others_.clear();
}

bool NeuralSpeaker::start(const VoiceVector& wake, const VoiceKeys& keys, const std::string& listener) {
    std::lock_guard<std::mutex> lock(mu_);
    clear_locked(); active_ = false;
    profile_.clear(); others_.clear();
    if (wake.size() != kDim || !model_.ready() || identify_voice(keys, wake) != listener) return false;
    anchor_ = adapted_ = wake;
    for (const auto& entry : keys) {
        if (entry.first == listener) profile_ = entry.second;
        else others_.push_back(entry.second);
    }
    if (!worker_.joinable()) worker_ = std::thread(&NeuralSpeaker::run, this);
    active_ = true;
    return true;
}

bool NeuralSpeaker::matches(const SpeakerPcm& pcm) const {
    return matches_key(model_.extract(pcm, 200));
}

bool NeuralSpeaker::matches_key(const VoiceVector& sample) const {
    std::lock_guard<std::mutex> lock(mu_);
    return active_ && voice_similarity(anchor_, sample) >= 0.50f &&
           (profile_.empty() || voice_similarity(profile_, sample) >= 0.43f) && !closer_to_other(sample);
}

// Одна только похожесть на инициатора недостаточна, если другой профиль семьи подходит не хуже.
bool NeuralSpeaker::closer_to_other(const VoiceVector& sample) const {
    const float score = voice_similarity(profile_.empty() ? anchor_ : profile_, sample);
    for (const auto& other : others_) {
        const float candidate = voice_similarity(other, sample);
        if (candidate >= 0.45f && candidate + 0.06f >= score) return true;
    }
    return false;
}

bool NeuralSpeaker::pending() const {
    std::lock_guard<std::mutex> lock(mu_);
    return active_ && (current_.voiced || processing_ == epoch_ || !jobs_.empty() || !accepted_.empty());
}

// Пакет до 800 мс с короткой предзаписью. Пропущенная эпоха, перегрузка или смена
// направления означают сброс; ни при каких условиях не выдаём необработанный звук.
SpeakerPcm NeuralSpeaker::feed(const int16_t* pcm, size_t n, bool speech, bool reply, bool vad_speech) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!active_ || !pcm || !n || n > 16000) return {};
    if (reply != reply_) { clear_locked(); reply_ = reply; }
    auto& w = current_;
    if (!w.voiced && !speech && w.pcm.size() >= 1600) {
        w.pcm.erase(w.pcm.begin(), w.pcm.begin()+std::min(n,w.pcm.size()));
    }
    w.pcm.insert(w.pcm.end(), pcm, pcm+n);
    if (speech) { w.voiced += n; w.trailing = 0; }
    else w.trailing += n;
    if (w.voiced && vad_speech) ++w.speech_windows;
    if (w.voiced && (w.pcm.size() >= 12800 || w.trailing >= 2880)) {
        if (w.voiced >= 3200 && (!reply || w.speech_windows >= 3)) {
            if (jobs_.size() >= 2) { clear_locked(); ++rejected_; return {}; }
            w.epoch = epoch_; jobs_.push_back(std::move(w)); cv_.notify_one();
        }
        w = {};
    }
    if (accepted_.empty()) return {};
    auto out = std::move(accepted_.front()); accepted_.pop_front();
    return out;
}

// Опорный образец неизменен. Адаптация разрешена только после уверенного совпадения
// с ним и, если выбран профиль, с зарегистрированным образцом; на диск она не пишется.
void NeuralSpeaker::run() {
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        cv_.wait(lock, [&]{ return stopping_ || !jobs_.empty(); });
        if (stopping_) return;
        auto w = std::move(jobs_.front()); jobs_.pop_front(); processing_ = w.epoch;
        lock.unlock();
        auto sample = model_.extract(w.pcm, 180);
        lock.lock();
        processing_ = 0;
        if (!active_ || w.epoch != epoch_ || stopping_) continue;
        const float base = voice_similarity(sample, anchor_);
        const float recent = voice_similarity(sample, adapted_);
        const float known = voice_similarity(sample, profile_);
        const bool ok = profile_.empty() ? base >= 0.37f && recent >= 0.42f :
            known >= 0.51f && base >= 0.23f && (known >= 0.60f || recent >= 0.34f);
        if (!ok || closer_to_other(sample) || accepted_.size() >= 2) { ++rejected_; continue; }
        if (base >= 0.55f && (profile_.empty() || known >= 0.65f)) {
            for (size_t i = 0; i < sample.size(); ++i)
                sample[i] = anchor_[i]*0.55f + adapted_[i]*0.25f + sample[i]*0.20f;
            adapted_ = normalized(std::move(sample));
        }
        accepted_.push_back(std::move(w.pcm));
    }
}
} // namespace openstation
