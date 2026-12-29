#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace openstation {

// Срез кольцевого PCM-буфера захвата (16 кГц моно s16le).
struct PcmRingView {
    // Указатель на массив сэмплов кольца.
    const int16_t* data = nullptr;
    // Полная ёмкость массива data в сэмплах.
    size_t capacity = 0;
    // Индекс следующей позиции записи в кольце.
    size_t head = 0;
    // Число актуальных сэмплов, накопленных в кольце.
    size_t count = 0;
    // Монотонный индекс сэмпла захвата, соответствующий head.
    uint64_t end_sample = 0;
};

// Конфигурация локальной проверки голоса инициатора диалога.
struct CallerVoiceConfig {
    // Длительность окна извлечения имени из конца среза или кольца, мс.
    int enroll_window_ms = 1100;
    // Максимальный буфер удержания начала фразы до принятия решения, мс.
    int onset_buffer_ms = 720;
    // Допустимая пауза внутри речи инициатора до перепроверки нового сегмента, мс.
    int segment_hangover_ms = 280;
    // Интервал подтверждения подмены говорящего внутри непрерывной речи, мс.
    int mid_switch_reject_ms = 160;
};

// Результат построения временного акустического эталона инициатора.
struct CallerEnrollResult {
    // true, если удалось построить подтверждённый эталон тембра.
    bool ok = false;
    // Число вокализованных фреймов, вошедших в эталон.
    int voiced_frames = 0;
    // Итоговая уверенность эталона в диапазоне [0..1].
    float confidence = 0.0f;
    // Медианная частота основного тона F0 эталона в Гц (справочно).
    float pitch_hz = 0.0f;
};

// Результат проверки одного фрагмента (например, повторного имени) против эталона.
struct CallerMatchResult {
    // true, если фрагмент уверенно соответствует активному эталону инициатора.
    bool matched = false;
    // true, если на момент проверки существовал подтверждённый эталон.
    bool has_enrollment = false;
    // Число вокализованных фреймов, оценённых во фрагменте.
    int voiced_frames = 0;
    // Интегральная оценка сходства тембра и голоса в диапазоне [0..1].
    float similarity = 0.0f;
    // Уверенность оценки в диапазоне [0..1].
    float confidence = 0.0f;
};

// Решение потокового фильтра для поданного блока PCM.
enum class CallerFeedDecision {
    // Нет подтверждённого эталона: ввод закрыт (fail-closed).
    NoEnrollment = 0,
    // Тишина или стационарный шум без речи.
    Silence = 1,
    // Начало фразы буферизуется до достаточной уверенности.
    Pending = 2,
    // Речь подтверждена как голос инициатора.
    Accepted = 3,
    // Речь отвергнута (чужой голос, подмена на ходу или неуверенность).
    Rejected = 4
};

// Результат потоковой обработки очередного блока PCM (16 кГц моно).
struct CallerFeedResult {
    // Итоговое решение фильтра для текущего вызова feed().
    CallerFeedDecision decision = CallerFeedDecision::Silence;
    // true только для подтверждённой активной речи инициатора (для продления слушания).
    bool voice_activity = false;
    // true, если внутри ранее принятого сегмента сработало отсечение постороннего.
    bool switched_mid_segment = false;
    // Последняя вычисленная оценка сходства в диапазоне [0..1].
    float similarity = 0.0f;
    // Последняя вычисленная уверенность окна в диапазоне [0..1].
    float confidence = 0.0f;
};

// Агрегированные счётчики модуля без аудиоданных и без векторов слепка.
struct CallerVoiceStats {
    uint64_t enroll_ok = 0;
    uint64_t enroll_failed = 0;
    uint64_t repeat_matches_accepted = 0;
    uint64_t repeat_matches_rejected = 0;
    uint64_t segments_accepted = 0;
    uint64_t segments_rejected = 0;
    uint64_t mid_segment_switches = 0;
    uint64_t frames_accepted = 0;
    uint64_t frames_rejected = 0;
    uint64_t frames_silence = 0;
    uint64_t frames_pending = 0;
    uint64_t frames_no_enrollment = 0;
    float last_similarity = 0.0f;
    float last_confidence = 0.0f;
};

// Локальный модуль проверки голоса инициатора диалога на 16 кГц PCM16.
// Строит временный акустический слепок тембра в RAM и фильтрует речь до отправки,
// не сохраняя аудио или признаки на диск и не определяя личность пользователя.
class CallerVoice {
public:
    // Рабочая частота дискретизации входного моно-сигнала PCM16.
    static constexpr int kSampleRate = 16000;
    // Номинальный размер одного 20-мс кадра захвата (поддерживаются и иные размеры).
    static constexpr size_t kNominalFrameSamples = 320;
    // Внутренний шаг спектрально-кепстрального анализа (10 мс).
    static constexpr size_t kHopSamples = 160;

    // Создаёт модуль с настройками по умолчанию.
    CallerVoice();

    // Создаёт модуль с заданной конфигурацией временных окон cfg.
    explicit CallerVoice(const CallerVoiceConfig& cfg);

    // Освобождает внутреннее состояние и затирает временный слепок в памяти.
    ~CallerVoice();

    CallerVoice(const CallerVoice&) = delete;
    CallerVoice& operator=(const CallerVoice&) = delete;
    CallerVoice(CallerVoice&&) noexcept;
    CallerVoice& operator=(CallerVoice&&) noexcept;

    // Строит временный эталон тембра по линейному PCM-срезу фрагмента имени.
    // Предварительно сбрасывает прошлый эталон (fail-closed при неуспехе).
    CallerEnrollResult enroll(const int16_t* samples, size_t count, float noise_rms = 0.0f);

    // Извлекает фрагмент имени из кольца ring до позиции detected_end_sample и строит эталон.
    // При detected_end_sample == 0 использует хвост кольца длиной enroll_window_ms.
    CallerEnrollResult enroll(const PcmRingView& ring, uint64_t detected_end_sample,
                              float noise_rms = 0.0f);

    // Для повторного произнесения того же имени требуем более близкого тембра,
    // чем для команды с другими фонемами. Эталон при сравнении не меняется.
    CallerMatchResult matches(const int16_t* samples, size_t count, float noise_rms = 0.0f,
                              bool same_keyword = false);

    // Извлекает фрагмент из кольца ring до detected_end_sample и сравнивает с эталоном.
    // При отсутствии эталона или недостаточной речи возвращает matched = false.
    CallerMatchResult matches(const PcmRingView& ring, uint64_t detected_end_sample,
                              float noise_rms = 0.0f);

    // Обрабатывает потоковый блок PCM произвольной длины count и помещает принятый PCM в out_pcm.
    // В начале всегда очищает out_pcm; при отказе, ожидании, тишине или без эталона out_pcm пуст.
    CallerFeedResult feed(const int16_t* samples, size_t count, float noise_rms,
                          std::vector<int16_t>& out_pcm);

    // Возвращает true, если сейчас зафиксирован подтверждённый эталон инициатора.
    bool locked() const;

    // Сбрасывает текущий сегмент, буфер начала фразы и скользящее окно при смене фазы.
    // Сохраняет активный эталон инициатора и накопленные счётчики статистики.
    void reset_segment();

    // Полностью очищает эталон, текущий сегмент и буферы (locked() становится false).
    // Счётчики статистики сохраняются до явного вызова reset_stats().
    void reset();

    // Псевдоним reset(): удаляет эталон и сбрасывает сегментные буферы.
    void clear();

    // Обнуляет все диагностические счётчики модуля.
    void reset_stats();

    // Возвращает снимок агрегированных счётчиков без аудио и векторов признаков.
    CallerVoiceStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace openstation
