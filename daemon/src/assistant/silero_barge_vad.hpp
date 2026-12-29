#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace openstation {

// Локальный детектор речи Silero VAD на ONNX Runtime C API для умного перебивания.
class SileroBargeVad {
public:
    static constexpr size_t kWindowSamples = 512;
    static constexpr size_t kStateSize = 128; // Форма скрытого состояния [2, 1, 64].
    static constexpr size_t kFifoCapacity = 1024;

    // Результат подачи очередного PCM-кадра в потоковый Silero VAD.
    struct StepResult {
        bool evaluated = false;
        float prob = 0.0f;
    };

    SileroBargeVad();
    ~SileroBargeVad();

    SileroBargeVad(const SileroBargeVad&) = delete;
    SileroBargeVad& operator=(const SileroBargeVad&) = delete;
    SileroBargeVad(SileroBargeVad&&) noexcept;
    SileroBargeVad& operator=(SileroBargeVad&&) noexcept;

    // Однократно загружает libonnxruntime.so и модель Silero VAD по путям или переменным среды.
    // При неуспехе запоминает попытку, чтобы не повторять dlopen до явного вызова reload().
    bool ensure_loaded(const std::string& model_path = "",
                       const std::string& ort_lib_path = "");

    // Освобождает текущую сессию и принудительно загружает библиотеку и модель заново.
    bool reload(const std::string& model_path = "",
                const std::string& ort_lib_path = "");

    // Полностью освобождает ORT-объекты и закрывает дескриптор динамической библиотеки.
    void unload();

    // Возвращает true, если модель и сессия ONNX Runtime готовы к инференсу.
    bool is_loaded() const;

    // Возвращает описание последней ошибки загрузки или выполнения модели.
    std::string last_error() const;

    // Обнуляет LSTM-состояние (h, c), внутренний буфер сэмплов и последнюю вероятность.
    void reset_state();

    // Добавляет сэмплы 16 кГц s16le моно в фиксированный FIFO и запускает инференс окнами по 512.
    StepResult feed_pcm_16k(const int16_t* samples, size_t count);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace openstation
