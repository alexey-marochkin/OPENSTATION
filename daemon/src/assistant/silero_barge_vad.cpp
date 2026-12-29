#include "assistant/silero_barge_vad.hpp"

#include "onnxruntime_c_api.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <sys/stat.h>
#include <vector>

namespace openstation {

namespace {

constexpr const char* kDefaultModelPath = "/data/local/openstation/models/silero_vad.int8.onnx";
constexpr const char* kDefaultOrtLibPath = "/data/local/openstation/lib/libonnxruntime.so";
constexpr const char* kFallbackOrtLibPath = "libonnxruntime.so";
constexpr int kMinOrtApiVersion = 17;

// Проверяет наличие непустого файла модели по указанному пути.
bool model_file_exists(const std::string& path) {
    if (path.empty()) return false;
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && st.st_size > 0;
}

// Извлекает минорную версию из строки вида "1.22.0" и ограничивает её [17, ORT_API_VERSION].
uint32_t parse_ort_api_version(const char* version_str) {
    int minor = static_cast<int>(ORT_API_VERSION);
    if (version_str) {
        const char* dot = std::strchr(version_str, '.');
        if (version_str[0] == '1' && dot == version_str + 1 && dot[1] >= '0' && dot[1] <= '9') {
            char* end = nullptr;
            const long parsed = std::strtol(dot + 1, &end, 10);
            if (end != dot + 1 && parsed > 0 && parsed <= 1000) {
                minor = static_cast<int>(parsed);
            }
        }
    }
    return static_cast<uint32_t>(std::clamp(minor, kMinOrtApiVersion, static_cast<int>(ORT_API_VERSION)));
}

// Разрешает путь к ONNX-модели: аргумент -> OPENSTATION_SILERO_VAD_MODEL -> путь по умолчанию.
std::string resolve_model_path(const std::string& explicit_path) {
    if (!explicit_path.empty()) return explicit_path;
    if (const char* env = std::getenv("OPENSTATION_SILERO_VAD_MODEL"); env && env[0] != '\0') {
        return std::string(env);
    }
    return kDefaultModelPath;
}

// Формирует список кандидатов пути к libonnxruntime.so по приоритету.
std::vector<std::string> resolve_ort_lib_candidates(const std::string& explicit_path) {
    if (!explicit_path.empty()) return {explicit_path};
    if (const char* env = std::getenv("OPENSTATION_ORT_LIB"); env && env[0] != '\0') {
        return {std::string(env)};
    }
    return {kDefaultOrtLibPath, kFallbackOrtLibPath};
}

} // namespace

struct SileroBargeVad::Impl {
    void* dl = nullptr;
    const OrtApi* ort = nullptr;
    OrtEnv* env = nullptr;
    OrtSessionOptions* opts = nullptr;
    OrtSession* session = nullptr;
    OrtMemoryInfo* mem = nullptr;
    OrtValue* x_tensor = nullptr;
    OrtValue* h_tensor = nullptr;
    OrtValue* c_tensor = nullptr;

    // Фиксированные буферы, адреса которых привязаны к постоянным OrtValue на время жизни сессии.
    std::array<float, SileroBargeVad::kWindowSamples> x{};
    std::array<float, SileroBargeVad::kStateSize> h{};
    std::array<float, SileroBargeVad::kStateSize> c{};
    std::array<float, SileroBargeVad::kFifoCapacity> fifo{};
    size_t fifo_len = 0;
    float last_prob = 0.0f;

    bool loaded = false;
    bool load_attempted = false;
    std::string last_error;

    // Освобождает все ORT-объекты в обратном порядке создания и закрывает libonnxruntime.so.
    void release_runtime() {
        if (ort) {
            if (c_tensor) {
                ort->ReleaseValue(c_tensor);
                c_tensor = nullptr;
            }
            if (h_tensor) {
                ort->ReleaseValue(h_tensor);
                h_tensor = nullptr;
            }
            if (x_tensor) {
                ort->ReleaseValue(x_tensor);
                x_tensor = nullptr;
            }
            if (mem) {
                ort->ReleaseMemoryInfo(mem);
                mem = nullptr;
            }
            if (session) {
                ort->ReleaseSession(session);
                session = nullptr;
            }
            if (opts) {
                ort->ReleaseSessionOptions(opts);
                opts = nullptr;
            }
            if (env) {
                ort->ReleaseEnv(env);
                env = nullptr;
            }
            ort = nullptr;
        }
        if (dl) {
            ::dlclose(dl);
            dl = nullptr;
        }
        loaded = false;
    }

    // Обнуляет скрытое LSTM-состояние и накопленные сэмплы FIFO.
    void reset_state() {
        h.fill(0.0f);
        c.fill(0.0f);
        fifo_len = 0;
        last_prob = 0.0f;
    }

    ~Impl() {
        release_runtime();
    }
};

SileroBargeVad::SileroBargeVad() : impl_(std::make_unique<Impl>()) {}

SileroBargeVad::~SileroBargeVad() = default;

SileroBargeVad::SileroBargeVad(SileroBargeVad&&) noexcept = default;

SileroBargeVad& SileroBargeVad::operator=(SileroBargeVad&&) noexcept = default;

bool SileroBargeVad::ensure_loaded(const std::string& model_path,
                                   const std::string& ort_lib_path) {
    if (!impl_) impl_ = std::make_unique<Impl>();
    if (impl_->loaded) return true;
    if (impl_->load_attempted) return false;
    return reload(model_path, ort_lib_path);
}

bool SileroBargeVad::reload(const std::string& model_path,
                            const std::string& ort_lib_path) {
    if (!impl_) impl_ = std::make_unique<Impl>();
    impl_->release_runtime();
    impl_->reset_state();
    impl_->x.fill(0.0f);
    impl_->fifo.fill(0.0f);
    impl_->load_attempted = true;
    impl_->last_error.clear();

    auto fail = [&](const std::string& msg) {
        impl_->release_runtime();
        impl_->last_error = msg;
        return false;
    };

    const std::string resolved_model = resolve_model_path(model_path);
    if (!model_file_exists(resolved_model)) {
        return fail("Silero VAD model not found: " + resolved_model);
    }

    const auto lib_candidates = resolve_ort_lib_candidates(ort_lib_path);
    std::string last_dl_err;
    for (const auto& candidate : lib_candidates) {
        impl_->dl = ::dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (impl_->dl) break;
        const char* de = ::dlerror();
        last_dl_err = "dlopen(" + candidate + "): " + (de ? de : "unknown error");
    }
    if (!impl_->dl) {
        return fail(last_dl_err.empty() ? "dlopen(libonnxruntime.so) failed" : last_dl_err);
    }

    using GetApiBaseFn = const OrtApiBase* (*)(void);
    void* sym = ::dlsym(impl_->dl, "OrtGetApiBase");
    if (!sym) {
        return fail("OrtGetApiBase symbol missing in libonnxruntime.so");
    }
    GetApiBaseFn get_base = nullptr;
    std::memcpy(&get_base, &sym, sizeof(get_base));

    const OrtApiBase* base = get_base ? get_base() : nullptr;
    if (!base) {
        return fail("OrtGetApiBase() returned null");
    }
    const char* ver_str = base->GetVersionString ? base->GetVersionString() : nullptr;
    const uint32_t api_ver = parse_ort_api_version(ver_str);
    impl_->ort = base->GetApi(api_ver);
    if (!impl_->ort && api_ver != static_cast<uint32_t>(kMinOrtApiVersion)) {
        impl_->ort = base->GetApi(static_cast<uint32_t>(kMinOrtApiVersion));
    }
    if (!impl_->ort) {
        return fail("ONNX Runtime GetApi(" + std::to_string(api_ver) + ") returned null");
    }

    const OrtApi* ort = impl_->ort;
    auto check = [&](OrtStatus* st, const char* what) -> bool {
        if (!st) return true;
        const char* msg = ort->GetErrorMessage(st);
        const std::string full = std::string("ORT ") + what + ": " + (msg ? msg : "unknown");
        ort->ReleaseStatus(st);
        return fail(full);
    };

    if (!check(ort->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "silero_barge_vad", &impl_->env), "CreateEnv")) {
        return false;
    }
    if (!check(ort->CreateSessionOptions(&impl_->opts), "CreateSessionOptions")) {
        return false;
    }
    if (!check(ort->SetIntraOpNumThreads(impl_->opts, 1), "SetIntraOpNumThreads")) {
        return false;
    }
    if (!check(ort->SetInterOpNumThreads(impl_->opts, 1), "SetInterOpNumThreads")) {
        return false;
    }
    if (!check(ort->SetSessionGraphOptimizationLevel(impl_->opts, ORT_ENABLE_ALL),
               "SetSessionGraphOptimizationLevel")) {
        return false;
    }
    if (!check(ort->CreateSession(impl_->env, resolved_model.c_str(), impl_->opts, &impl_->session),
               "CreateSession")) {
        return false;
    }
    if (!check(ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &impl_->mem),
               "CreateCpuMemoryInfo")) {
        return false;
    }

    static constexpr int64_t kXShape[2] = {1, static_cast<int64_t>(kWindowSamples)};
    static constexpr int64_t kStateShape[3] = {2, 1, 64};

    if (!check(ort->CreateTensorWithDataAsOrtValue(
                   impl_->mem, impl_->x.data(), impl_->x.size() * sizeof(float),
                   kXShape, 2, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &impl_->x_tensor),
               "CreateTensor(x)")) {
        return false;
    }
    if (!check(ort->CreateTensorWithDataAsOrtValue(
                   impl_->mem, impl_->h.data(), impl_->h.size() * sizeof(float),
                   kStateShape, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &impl_->h_tensor),
               "CreateTensor(h)")) {
        return false;
    }
    if (!check(ort->CreateTensorWithDataAsOrtValue(
                   impl_->mem, impl_->c.data(), impl_->c.size() * sizeof(float),
                   kStateShape, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &impl_->c_tensor),
               "CreateTensor(c)")) {
        return false;
    }

    impl_->loaded = true;
    return true;
}

void SileroBargeVad::unload() {
    if (!impl_) return;
    impl_->release_runtime();
    impl_->reset_state();
    impl_->load_attempted = false;
    impl_->last_error.clear();
}

bool SileroBargeVad::is_loaded() const {
    return impl_ && impl_->loaded;
}

std::string SileroBargeVad::last_error() const {
    return impl_ ? impl_->last_error : std::string();
}

void SileroBargeVad::reset_state() {
    if (!impl_) return;
    impl_->reset_state();
}

SileroBargeVad::StepResult SileroBargeVad::feed_pcm_16k(const int16_t* samples, size_t count) {
    StepResult out{};
    if (!impl_ || !impl_->loaded || !samples || count == 0) {
        return out;
    }

    const OrtApi* ort = impl_->ort;
    static constexpr const char* kInputNames[3] = {"x", "h", "c"};
    static constexpr const char* kOutputNames[3] = {"prob", "new_h", "new_c"};
    const OrtValue* inputs[3] = {impl_->x_tensor, impl_->h_tensor, impl_->c_tensor};

    size_t pos = 0;
    while (pos < count) {
        if (impl_->fifo_len >= kFifoCapacity) {
            // Защита от переполнения: сдвигаем самые старые сэмплы, освобождая место.
            const size_t drop = kWindowSamples;
            const size_t rem = impl_->fifo_len - drop;
            if (rem > 0) {
                std::memmove(impl_->fifo.data(), impl_->fifo.data() + drop, rem * sizeof(float));
            }
            impl_->fifo_len = rem;
        }
        const size_t space = kFifoCapacity - impl_->fifo_len;
        const size_t take = std::min(count - pos, space);
        for (size_t i = 0; i < take; ++i) {
            impl_->fifo[impl_->fifo_len + i] = static_cast<float>(samples[pos + i]) / 32768.0f;
        }
        impl_->fifo_len += take;
        pos += take;

        while (impl_->fifo_len >= kWindowSamples) {
            std::memcpy(impl_->x.data(), impl_->fifo.data(), kWindowSamples * sizeof(float));
            const size_t rem = impl_->fifo_len - kWindowSamples;
            if (rem > 0) {
                std::memmove(impl_->fifo.data(), impl_->fifo.data() + kWindowSamples, rem * sizeof(float));
            }
            impl_->fifo_len = rem;

            OrtValue* outputs[3] = {nullptr, nullptr, nullptr};
            OrtStatus* run_st = ort->Run(
                impl_->session, nullptr, kInputNames, inputs, 3, kOutputNames, 3, outputs);

            auto release_outputs = [&]() {
                for (OrtValue*& v : outputs) {
                    if (v) {
                        ort->ReleaseValue(v);
                        v = nullptr;
                    }
                }
            };

            if (run_st) {
                const char* msg = ort->GetErrorMessage(run_st);
                impl_->last_error = std::string("ORT Run: ") + (msg ? msg : "unknown");
                ort->ReleaseStatus(run_st);
                release_outputs();
                return out;
            }

            auto read_float_tensor = [&](OrtValue* val, size_t min_elems, float*& data_out) -> bool {
                data_out = nullptr;
                if (!val) return false;
                OrtTensorTypeAndShapeInfo* info = nullptr;
                OrtStatus* st = ort->GetTensorTypeAndShape(val, &info);
                if (st) {
                    ort->ReleaseStatus(st);
                    return false;
                }
                size_t elems = 0;
                st = ort->GetTensorShapeElementCount(info, &elems);
                ort->ReleaseTensorTypeAndShapeInfo(info);
                if (st) {
                    ort->ReleaseStatus(st);
                    return false;
                }
                if (elems < min_elems) return false;
                void* raw_ptr = nullptr;
                st = ort->GetTensorMutableData(val, &raw_ptr);
                if (st) {
                    ort->ReleaseStatus(st);
                    return false;
                }
                data_out = static_cast<float*>(raw_ptr);
                return data_out != nullptr;
            };

            float* prob_data = nullptr;
            float* new_h_data = nullptr;
            float* new_c_data = nullptr;
            const bool ok_prob = read_float_tensor(outputs[0], 1, prob_data);
            const bool ok_h = read_float_tensor(outputs[1], kStateSize, new_h_data);
            const bool ok_c = read_float_tensor(outputs[2], kStateSize, new_c_data);

            if (ok_prob && ok_h && ok_c) {
                const float raw_prob = prob_data[0];
                const float prob = std::isfinite(raw_prob) ? std::clamp(raw_prob, 0.0f, 1.0f) : 0.0f;
                std::memcpy(impl_->h.data(), new_h_data, kStateSize * sizeof(float));
                std::memcpy(impl_->c.data(), new_c_data, kStateSize * sizeof(float));
                impl_->last_prob = prob;
                if (!out.evaluated || prob > out.prob) {
                    out.prob = prob;
                }
                out.evaluated = true;
            } else {
                impl_->last_error = "ORT Run returned unexpected Silero VAD output tensors";
                release_outputs();
                return out;
            }
            release_outputs();
        }
    }

    return out;
}

} // namespace openstation
