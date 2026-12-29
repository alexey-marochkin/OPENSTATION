#include "assistant/caller_voice.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace openstation;

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr int kSr = CallerVoice::kSampleRate;

// Полосовой биквад-резонатор форманты с нормированным пиковым усилением ~1.0.
struct BiquadResonator {
    float b0 = 0.0f;
    float a1 = 0.0f;
    float a2 = 0.0f;
    float y1 = 0.0f;
    float y2 = 0.0f;

    // Настраивает частоту freq_hz и ширину полосы bw_hz при частоте kSr.
    void configure(float freq_hz, float bw_hz) {
        const float r = std::exp(-kPi * bw_hz / static_cast<float>(kSr));
        const float w = 2.0f * kPi * freq_hz / static_cast<float>(kSr);
        a1 = -2.0f * r * std::cos(w);
        a2 = r * r;
        b0 = (1.0f - r) * std::sqrt(std::max(0.05f, 1.0f - 2.0f * r * std::cos(2.0f * w) + r * r));
    }

    // Пропускает один сэмпл через резонатор.
    float process(float x) {
        const float y = b0 * x - a1 * y1 - a2 * y2;
        y2 = y1;
        y1 = y;
        return y;
    }
};

// Профиль синтетического диктора: F0, масштаб тракта, верхние форманты и яркость.
struct SynthSpeaker {
    const char* name = "";
    float base_f0_hz = 130.0f;
    float tract_scale = 1.0f;
    float f3_hz = 2500.0f;
    float f4_hz = 3500.0f;
    float f5_hz = 4600.0f;
    float bw_scale = 1.0f;
    // Спектральная яркость гортанного источника и усиление верхних формант.
    float bright = 0.55f;
    float hi_gain = 0.55f;
};

// Описание гласной через базовые форманты F1 и F2.
struct Vowel {
    float f1 = 700.0f;
    float f2 = 1200.0f;
    int duration_ms = 180;
};

// Детерминированный ГПСЧ (LCG) для воспроизводимого шума.
float next_noise(uint32_t& state) {
    state = state * 1664525u + 1013904223u;
    const int32_t s = static_cast<int32_t>(state >> 8) - (1 << 23);
    return static_cast<float>(s) / static_cast<float>(1 << 23);
}

// Синтезирует формантную последовательность гласных с параллельными резонаторами F1..F5.
std::vector<int16_t> synth_utterance(const SynthSpeaker& spk,
                                     const std::vector<Vowel>& vowels,
                                     float gain = 1.0f,
                                     float f0_ratio = 1.0f,
                                     float noise_amp = 40.0f,
                                     uint32_t seed = 12345u) {
    std::vector<int16_t> out;
    int total_ms = 0;
    for (const auto& v : vowels) total_ms += v.duration_ms;
    out.reserve(static_cast<size_t>(total_ms) * 16U);

    BiquadResonator r1, r2, r3, r4, r5;
    float phase = 0.0f, prev_glottal = 0.0f, lp_state = 0.0f;
    uint32_t rng = seed;
    size_t sample_cursor = 0;
    const size_t total_samples = static_cast<size_t>(total_ms) * 16U;

    for (const auto& vw : vowels) {
        const size_t seg_n = static_cast<size_t>(vw.duration_ms) * 16U;
        r1.configure(vw.f1 * spk.tract_scale, 75.0f * spk.bw_scale);
        r2.configure(vw.f2 * spk.tract_scale, 110.0f * spk.bw_scale);
        r3.configure(spk.f3_hz, 140.0f * spk.bw_scale);
        r4.configure(spk.f4_hz, 190.0f * spk.bw_scale);
        r5.configure(spk.f5_hz, 240.0f * spk.bw_scale);

        for (size_t i = 0; i < seg_n; ++i, ++sample_cursor) {
            const float t = static_cast<float>(sample_cursor) /
                            static_cast<float>(std::max<size_t>(total_samples, 1));
            const float f0 = spk.base_f0_hz * f0_ratio * (1.0f + 0.03f * std::sin(2.0f * kPi * t * 1.2f));
            phase += f0 / static_cast<float>(kSr);
            if (phase >= 1.0f) phase -= 1.0f;

            // Гортанный импульс с крутизной закрытия, зависящей от spk.bright.
            float glottal = 0.0f;
            const float open_q = 0.30f + 0.32f * (1.0f - spk.bright);
            const float close_q = 0.04f + 0.14f * (1.0f - spk.bright);
            if (phase < open_q) {
                glottal = 0.5f * (1.0f - std::cos(kPi * phase / open_q));
            } else if (phase < open_q + close_q) {
                glottal = std::cos(0.5f * kPi * (phase - open_q) / close_q);
            }
            const float rad = glottal - 0.94f * prev_glottal;
            prev_glottal = glottal;
            const float alpha = 0.12f + 0.72f * spk.bright;
            lp_state += alpha * (rad - lp_state);
            const float src = rad * spk.bright + lp_state * (1.0f - spk.bright);

            // Параллельное сложение нормированных формант F1..F5.
            const float y = 1.00f * r1.process(src) +
                            0.72f * r2.process(src) +
                            0.65f * spk.hi_gain * r3.process(src) +
                            0.55f * spk.hi_gain * r4.process(src) +
                            0.45f * spk.hi_gain * r5.process(src);

            float env = 1.0f;
            const size_t fade = 192;
            if (i < fade) env = static_cast<float>(i) / static_cast<float>(fade);
            else if (i + fade > seg_n) env = static_cast<float>(seg_n - i) / static_cast<float>(fade);

            // После формантных фильтров тихая фраза должна оставаться речью, а не
            // сигналом ниже порога входного VAD. Для разных тембров выравниваем RMS.
            const float val = y * env * 12000.0f;
            out.push_back(static_cast<int16_t>(std::clamp(val, -32000.0f, 32000.0f)));
        }
    }
    double energy = 0;
    for (auto v : out) energy += static_cast<double>(v) * v;
    const double scale = 1000.0 * gain / std::max(1.0, std::sqrt(energy / std::max<size_t>(1, out.size())));
    for (auto& v : out) {
        const double mixed = scale * v + next_noise(rng) * noise_amp;
        v = static_cast<int16_t>(std::clamp(mixed, -32000.0, 32000.0));
    }
    return out;
}

// Генерирует тишину или стационарный шум заданной длительности и амплитуды.
std::vector<int16_t> synth_noise(int duration_ms, float amp, uint32_t seed = 999u) {
    std::vector<int16_t> out(static_cast<size_t>(duration_ms) * 16U, 0);
    uint32_t rng = seed;
    for (auto& s : out) {
        s = static_cast<int16_t>(std::clamp(next_noise(rng) * amp, -32000.0f, 32000.0f));
    }
    return out;
}

// Склеивает несколько PCM-векторов подряд.
std::vector<int16_t> concat_pcm(std::initializer_list<const std::vector<int16_t>*> parts) {
    size_t total = 0;
    for (const auto* p : parts) total += p->size();
    std::vector<int16_t> out;
    out.reserve(total);
    for (const auto* p : parts) out.insert(out.end(), p->begin(), p->end());
    return out;
}

// Читает 16-битный моно WAV 16 кГц и при необходимости обрезает краевую тишину.
bool read_wav_16k_mono(const std::string& path, std::vector<int16_t>& out) {
    out.clear();
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    char hdr[12];
    if (!f.read(hdr, 12)) return false;
    if (std::memcmp(hdr, "RIFF", 4) != 0 || std::memcmp(hdr + 8, "WAVE", 4) != 0) return false;
    uint16_t audio_fmt = 0, channels = 0, bits = 0;
    uint32_t sample_rate = 0;
    while (f) {
        char chunk_id[4];
        uint32_t chunk_sz = 0;
        if (!f.read(chunk_id, 4) || !f.read(reinterpret_cast<char*>(&chunk_sz), 4)) break;
        if (std::memcmp(chunk_id, "fmt ", 4) == 0 && chunk_sz >= 16) {
            uint32_t br = 0; uint16_t ba = 0;
            f.read(reinterpret_cast<char*>(&audio_fmt), 2);
            f.read(reinterpret_cast<char*>(&channels), 2);
            f.read(reinterpret_cast<char*>(&sample_rate), 4);
            f.read(reinterpret_cast<char*>(&br), 4);
            f.read(reinterpret_cast<char*>(&ba), 2);
            f.read(reinterpret_cast<char*>(&bits), 2);
            if (chunk_sz > 16) f.seekg(chunk_sz - 16, std::ios::cur);
        } else if (std::memcmp(chunk_id, "data", 4) == 0) {
            if (audio_fmt != 1 || channels != 1 || sample_rate != 16000 || bits != 16) return false;
            out.resize(chunk_sz / 2);
            f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size() * 2));
            return !out.empty();
        } else {
            f.seekg(chunk_sz + (chunk_sz & 1u), std::ios::cur);
        }
    }
    return false;
}

// Обрезает краевую тишину WAV-файла (оставляя по 80 мс полей) для честного расчёта доли речи.
std::vector<int16_t> trim_silence_edges(const std::vector<int16_t>& in) {
    size_t first = in.size(), last = 0;
    for (size_t i = 0; i < in.size(); ++i) {
        if (std::abs(static_cast<int>(in[i])) > 180) {
            if (first == in.size()) first = i;
            last = i;
        }
    }
    if (first >= last) return in;
    const size_t pad = 80 * 16U;
    first = (first > pad) ? (first - pad) : 0;
    last = std::min(in.size(), last + pad);
    return std::vector<int16_t>(in.begin() + static_cast<ptrdiff_t>(first),
                                in.begin() + static_cast<ptrdiff_t>(last));
}

// Масштабирует амплитуду PCM и добавляет воспроизводимый шум для стресс-проверки TTS.
std::vector<int16_t> degrade_pcm(const std::vector<int16_t>& in, float gain,
                                 float noise_amp, uint32_t seed) {
    std::vector<int16_t> out(in.size());
    uint32_t rng = seed;
    for (size_t i = 0; i < in.size(); ++i) {
        const float v = static_cast<float>(in[i]) * gain + next_noise(rng) * noise_amp;
        out[i] = static_cast<int16_t>(std::clamp(v, -32000.0f, 32000.0f));
    }
    return out;
}

// Прогоняет полный набор автономных unit-тестов CallerVoice и замер производительности.
void run_unit_tests() {
    // Два мужских тембра с ОДИНАКОВОЙ высотой F0 = 128 Гц (проверка отличия от F0-классификатора).
    const SynthSpeaker male_a{
        "male_a_128hz", 128.0f, 0.94f, 2250.0f, 3150.0f, 4150.0f, 0.85f, 0.22f, 0.30f
    };
    const SynthSpeaker male_b_same_f0{
        "male_b_128hz", 128.0f, 1.15f, 3100.0f, 4350.0f, 5700.0f, 1.30f, 0.92f, 1.15f
    };
    // Два женских тембра с ОДИНАКОВОЙ высотой F0 = 225 Гц.
    const SynthSpeaker female_a{
        "female_a_225hz", 225.0f, 0.98f, 2500.0f, 3450.0f, 4500.0f, 0.85f, 0.25f, 0.35f
    };
    const SynthSpeaker female_b_same_f0{
        "female_b_225hz", 225.0f, 1.20f, 3350.0f, 4650.0f, 5950.0f, 1.35f, 0.92f, 1.20f
    };

    const std::vector<Vowel> wake_vowels = {
        {730.0f, 1180.0f, 220},
        {310.0f, 2250.0f, 210},
        {710.0f, 1220.0f, 230},
    };
    const std::vector<Vowel> cmd_vowels = {
        {500.0f, 920.0f, 220},
        {360.0f, 820.0f, 220},
        {540.0f, 1850.0f, 220},
        {720.0f, 1200.0f, 240},
    };
    const std::vector<Vowel> bg_vowels = {
        {690.0f, 1210.0f, 240},
        {480.0f, 960.0f, 240},
        {320.0f, 2200.0f, 240},
        {550.0f, 1780.0f, 240},
    };

    const auto sil_300 = synth_noise(300, 20.0f, 11u);
    const auto sil_400 = synth_noise(400, 20.0f, 12u);

    // 1. Fail-closed без эталона: ввод закрыт, matches() отвергает и учитывает отказ в stats.
    {
        CallerVoice cv;
        assert(!cv.locked());
        const auto wake_a = synth_utterance(male_a, wake_vowels, 1.0f, 1.0f, 35.0f, 1u);
        std::vector<int16_t> out;
        auto fr = cv.feed(wake_a.data(), 320, 35.0f, out);
        assert(fr.decision == CallerFeedDecision::NoEnrollment);
        assert(!fr.voice_activity && out.empty());

        auto mr = cv.matches(wake_a.data(), wake_a.size(), 35.0f);
        assert(!mr.matched && !mr.has_enrollment);
        const auto st = cv.stats();
        assert(st.frames_no_enrollment == 1);
        assert(st.repeat_matches_rejected == 1 && st.repeat_matches_accepted == 0);
        std::printf("[OK] Тест 1: fail-closed без эталона\n");
    }

    // 2. Неудачный enroll (шум/тишина) сбрасывает прежний эталон и закрывает ввод.
    {
        CallerVoice cv;
        const auto wake_a = synth_utterance(male_a, wake_vowels, 1.0f, 1.0f, 35.0f, 2u);
        auto er_ok = cv.enroll(wake_a.data(), wake_a.size(), 35.0f);
        assert(er_ok.ok && cv.locked() && er_ok.voiced_frames >= 12);
        assert(er_ok.pitch_hz > 110.0f && er_ok.pitch_hz < 145.0f);

        const auto pure_noise = synth_noise(900, 650.0f, 3u);
        auto er_fail = cv.enroll(pure_noise.data(), pure_noise.size(), 400.0f);
        assert(!er_fail.ok && !cv.locked());

        std::vector<int16_t> out;
        auto fr = cv.feed(wake_a.data(), 320, 35.0f, out);
        assert(fr.decision == CallerFeedDecision::NoEnrollment && out.empty());
        assert(cv.stats().enroll_ok == 1 && cv.stats().enroll_failed == 1);
        std::printf("[OK] Тест 2: неудачный enroll сбрасывает старый эталон и не подхватывает чужого\n");
    }

    // 3. Разделение тембров одного пола и ОДИНАКОВОГО F0 (128 Гц и 225 Гц), буфер начала фразы.
    {
        CallerVoice cv;
        const auto wake_a = synth_utterance(male_a, wake_vowels, 1.0f, 1.0f, 35.0f, 10u);
        const auto cmd_a_quiet = synth_utterance(male_a, cmd_vowels, 0.42f, 1.04f, 35.0f, 11u);
        const auto wake_b = synth_utterance(male_b_same_f0, wake_vowels, 1.0f, 1.0f, 35.0f, 12u);
        const auto bg_b = synth_utterance(male_b_same_f0, bg_vowels, 1.0f, 1.0f, 35.0f, 13u);

        assert(cv.enroll(wake_a.data(), wake_a.size(), 35.0f).ok);
        auto m_same = cv.matches(cmd_a_quiet.data(), cmd_a_quiet.size(), 35.0f);
        auto m_other = cv.matches(wake_b.data(), wake_b.size(), 35.0f);
        std::printf("     male_a vs male_a(quiet,other vowels): sim=%.3f conf=%.3f matched=%d\n",
                    m_same.similarity, m_same.confidence, m_same.matched ? 1 : 0);
        std::printf("     male_a vs male_b(SAME 128Hz F0):      sim=%.3f conf=%.3f matched=%d\n",
                    m_other.similarity, m_other.confidence, m_other.matched ? 1 : 0);
        assert(m_same.matched && !m_other.matched);
        assert(m_same.similarity - m_other.similarity >= 0.15f);

        // Посторонний голос не проходит, не продлевает слушание и не обучает эталон.
        std::vector<int16_t> out;
        size_t bg_acc = 0;
        int bg_va = 0;
        for (size_t off = 0; off + 320 <= bg_b.size(); off += 320) {
            auto fr = cv.feed(bg_b.data() + off, 320, 35.0f, out);
            bg_acc += out.size();
            if (fr.voice_activity) ++bg_va;
        }
        assert(bg_acc == 0 && bg_va == 0);

        for (size_t off = 0; off + 320 <= sil_400.size(); off += 320) {
            auto fr = cv.feed(sil_400.data() + off, 320, 35.0f, out);
            assert(out.empty() && !fr.voice_activity);
        }

        // Команда инициатора (тише и другие гласные): удерживает начало слов и выдаёт целиком.
        std::vector<int16_t> acc_pcm;
        int pending_cnt = 0, accepted_cnt = 0;
        bool saw_onset = false;
        for (size_t off = 0; off + 320 <= cmd_a_quiet.size(); off += 320) {
            auto fr = cv.feed(cmd_a_quiet.data() + off, 320, 35.0f, out);
            if (fr.decision == CallerFeedDecision::Pending) ++pending_cnt;
            if (fr.decision == CallerFeedDecision::Accepted) {
                ++accepted_cnt;
                if (out.size() > 320) saw_onset = true;
            }
            acc_pcm.insert(acc_pcm.end(), out.begin(), out.end());
        }
        assert(pending_cnt > 0 && accepted_cnt > 0 && saw_onset);
        assert(acc_pcm.size() >= cmd_a_quiet.size() - 640);

        // Женские голоса с одинаковым F0 = 225 Гц.
        CallerVoice cv_f;
        const auto wake_fa = synth_utterance(female_a, wake_vowels, 1.0f, 1.0f, 35.0f, 20u);
        const auto cmd_fa = synth_utterance(female_a, cmd_vowels, 0.8f, 0.97f, 35.0f, 21u);
        const auto wake_fb = synth_utterance(female_b_same_f0, wake_vowels, 1.0f, 1.0f, 35.0f, 22u);
        assert(cv_f.enroll(wake_fa.data(), wake_fa.size(), 35.0f).ok);
        auto m_fa = cv_f.matches(cmd_fa.data(), cmd_fa.size(), 35.0f);
        auto m_fb = cv_f.matches(wake_fb.data(), wake_fb.size(), 35.0f);
        std::printf("     female_a vs female_a:                 sim=%.3f matched=%d\n", m_fa.similarity, m_fa.matched ? 1 : 0);
        std::printf("     female_a vs female_b(SAME 225Hz F0):  sim=%.3f matched=%d\n", m_fb.similarity, m_fb.matched ? 1 : 0);
        assert(m_fa.matched && !m_fb.matched);
        std::printf("[OK] Тест 3: разделение тембров одинакового пола/F0 и сохранение начала фразы\n");
    }

    // 4. Подмена говорящего на ходу без паузы (одинаковый F0 = 128 Гц) -> быстрое отсечение.
    {
        CallerVoice cv;
        const auto wake_a = synth_utterance(male_a, wake_vowels, 1.0f, 1.0f, 35.0f, 30u);
        const auto part_a = synth_utterance(male_a, cmd_vowels, 1.0f, 1.0f, 35.0f, 31u);
        const auto part_b = synth_utterance(male_b_same_f0, bg_vowels, 1.0f, 1.0f, 35.0f, 32u);
        const auto stitched = concat_pcm({&part_a, &part_b});
        assert(cv.enroll(wake_a.data(), wake_a.size(), 35.0f).ok);

        const size_t switch_sample = part_a.size();
        int detect_ms = -1;
        size_t leaked_samples = 0;
        std::vector<int16_t> out;
        for (size_t off = 0; off + 320 <= stitched.size(); off += 320) {
            auto fr = cv.feed(stitched.data() + off, 320, 35.0f, out);
            if (off >= switch_sample) {
                if (fr.switched_mid_segment && detect_ms < 0) {
                    detect_ms = static_cast<int>((off + 320 - switch_sample) / 16);
                }
                leaked_samples += out.size();
            }
        }
        std::printf("     mid-segment switch (same F0 128Hz): detected=%d ms, leaked=%zu ms\n",
                    detect_ms, leaked_samples / 16);
        assert(detect_ms > 0 && detect_ms <= 300);
        assert(leaked_samples <= 160 * 16U);
        assert(cv.stats().mid_segment_switches == 1);
        std::printf("[OK] Тест 4: быстрое отсечение подмены говорящего на ходу\n");
    }

    // 5. Кольцевой буфер PcmRingView (wrap-around, лаг детекции, чужой голос до имени).
    {
        const auto other_before = synth_utterance(male_b_same_f0, wake_vowels, 1.0f, 1.0f, 35.0f, 40u);
        const auto wake_a = synth_utterance(male_a, wake_vowels, 1.0f, 1.0f, 35.0f, 41u);
        const auto cmd_after = synth_utterance(female_a, cmd_vowels, 1.0f, 1.0f, 35.0f, 42u);
        const auto stream = concat_pcm({&other_before, &sil_300, &wake_a, &cmd_after});

        constexpr size_t kCap = 2500 * 16U;
        std::vector<int16_t> ring(kCap, 0);
        size_t head = 12345, count = 0;
        uint64_t end_sample = 100000;
        const uint64_t detected_end = end_sample + other_before.size() + sil_300.size() + wake_a.size();
        for (int16_t s : stream) {
            ring[head] = s;
            head = (head + 1) % kCap;
            if (count < kCap) ++count;
            ++end_sample;
        }

        PcmRingView view{ring.data(), ring.size(), head, count, end_sample};
        CallerVoice cv;
        assert(cv.enroll(view, detected_end, 35.0f).ok && cv.locked());

        const auto check_a = synth_utterance(male_a, cmd_vowels, 1.0f, 1.0f, 35.0f, 43u);
        const auto check_b = synth_utterance(male_b_same_f0, wake_vowels, 1.0f, 1.0f, 35.0f, 44u);
        assert(cv.matches(check_a.data(), check_a.size(), 35.0f).matched);
        assert(!cv.matches(check_b.data(), check_b.size(), 35.0f).matched);
        assert(cv.matches(view, detected_end, 35.0f).matched);
        assert(!cv.matches(view, end_sample - kCap - 100, 35.0f).matched);
        assert(cv.stats().repeat_matches_accepted == 2 && cv.stats().repeat_matches_rejected == 2);
        std::printf("[OK] Тест 5: PcmRingView с wrap-around, лагом и защитой от чужой речи до имени\n");
    }

    // 6. Произвольные размеры count (не кратные 320), reset_segment(), clear(), reset_stats().
    {
        CallerVoice cv;
        const auto wake_a = synth_utterance(male_a, wake_vowels, 1.0f, 1.0f, 35.0f, 50u);
        const auto cmd_a = synth_utterance(male_a, cmd_vowels, 1.0f, 1.0f, 35.0f, 51u);
        assert(cv.enroll(wake_a.data(), wake_a.size(), 35.0f).ok);

        const size_t chunks[] = {80, 160, 512, 640, 320, 1200, 95, 225};
        std::vector<int16_t> out, total_out;
        for (size_t pos = 0, ci = 0; pos < cmd_a.size(); ++ci) {
            const size_t n = std::min(chunks[ci % 8], cmd_a.size() - pos);
            cv.feed(cmd_a.data() + pos, n, 35.0f, out);
            total_out.insert(total_out.end(), out.begin(), out.end());
            pos += n;
        }
        assert(total_out.size() >= cmd_a.size() - 640);

        const auto st_before = cv.stats();
        cv.reset_segment();
        assert(cv.locked() && cv.stats().segments_accepted == st_before.segments_accepted);
        auto fr_sil = cv.feed(sil_300.data(), 320, 35.0f, out);
        assert(fr_sil.decision == CallerFeedDecision::Silence && out.empty());

        cv.clear();
        assert(!cv.locked());
        auto fr_clr = cv.feed(cmd_a.data(), 320, 35.0f, out);
        assert(fr_clr.decision == CallerFeedDecision::NoEnrollment && out.empty());

        cv.reset_stats();
        assert(cv.stats().frames_no_enrollment == 0 && cv.stats().enroll_ok == 0);
        std::printf("[OK] Тест 6: произвольные размеры count, reset_segment(), clear(), reset_stats()\n");
    }

    // 7. Бенчмарк производительности на 16 кГц: тишина, свой голос и отклоняемый голос.
    {
        CallerVoice cv;
        const auto wake_a = synth_utterance(male_a, wake_vowels, 1.0f, 1.0f, 35.0f, 60u);
        const auto own = synth_utterance(male_a, cmd_vowels, 1.0f, 1.0f, 35.0f, 61u);
        const auto foreign = synth_utterance(male_b_same_f0, bg_vowels, 1.0f, 1.0f, 35.0f, 62u);
        const auto quiet = synth_noise(900, 20.0f, 63u);
        assert(cv.enroll(wake_a.data(), wake_a.size(), 35.0f).ok);

        auto bench = [&](const char* label, const std::vector<int16_t>& pcm) {
            cv.reset_segment();
            std::vector<int16_t> out;
            out.reserve(4096);
            const auto t0 = std::chrono::steady_clock::now();
            size_t samples = 0;
            for (int rep = 0; rep < 20; ++rep) {
                for (size_t off = 0; off + 320 <= pcm.size(); off += 320) {
                    cv.feed(pcm.data() + off, 320, 35.0f, out);
                    samples += 320;
                }
            }
            const auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            const double sec = static_cast<double>(samples) / 16000.0;
            std::printf("[PERF] %-14s: %.1f с за %.2f мс (%.2f мс/с, RTF=%.4f)\n",
                        label, sec, ms, ms / sec, (ms / 1000.0) / sec);
        };
        bench("тишина", quiet);
        bench("свой голос", own);
        bench("отклоняемый", foreign);
    }
}

// Опциональная оценка качества на локально синтезированных TTS WAV (--tts-dir / --tts-only).
int run_tts_evaluation(const std::string& dir) {
    struct VoiceSet {
        const char* id;
        std::vector<int16_t> wake, cmd1, cmd2, repeat_wake;
    };
    const char* ids[] = {"irina_ru", "pavel_ru", "david_en", "mark_en", "zira_en"};
    std::vector<VoiceSet> sets;
    for (const char* id : ids) {
        VoiceSet vs{id, {}, {}, {}, {}};
        bool ok = read_wav_16k_mono(dir + "/" + id + "_wake.wav", vs.wake) &&
                  read_wav_16k_mono(dir + "/" + id + "_cmd1.wav", vs.cmd1) &&
                  read_wav_16k_mono(dir + "/" + id + "_cmd2.wav", vs.cmd2) &&
                  read_wav_16k_mono(dir + "/" + id + "_repeat.wav", vs.repeat_wake);
        if (ok) {
            vs.cmd1 = trim_silence_edges(vs.cmd1);
            vs.cmd2 = trim_silence_edges(vs.cmd2);
            sets.push_back(std::move(vs));
        }
    }
    if (sets.size() < 2) return 1;

    std::printf("\n=== Оценка на %zu локальных TTS-голосах (без пользовательских данных) ===\n", sets.size());
    int same_cmd_ok = 0, same_cmd_tot = 0, diff_cmd_rej = 0, diff_cmd_tot = 0;
    int same_rep_ok = 0, diff_rep_rej = 0, diff_rep_tot = 0;
    int streams_rejected = 0, streams_other = 0;

    for (size_t i = 0; i < sets.size(); ++i) {
        CallerVoice cv;
        const auto er = cv.enroll(sets[i].wake.data(), sets[i].wake.size(), 0.0f);
        std::printf("\nEnroll [%-8s]: ok=%d voiced=%2d conf=%.3f f0=%.1f Hz\n",
                    sets[i].id, er.ok ? 1 : 0, er.voiced_frames, er.confidence, er.pitch_hz);
        if (!er.ok) continue;

        const auto m_rep = cv.matches(sets[i].repeat_wake.data(), sets[i].repeat_wake.size(), 0.0f, true);
        const auto m_c1 = cv.matches(sets[i].cmd1.data(), sets[i].cmd1.size(), 0.0f);
        const auto m_c2 = cv.matches(sets[i].cmd2.data(), sets[i].cmd2.size(), 0.0f);
        // Тест устойчивости к тихому голосу (-8 дБ) и комнатному шуму.
        const auto c1_noisy = degrade_pcm(sets[i].cmd1, 0.40f, 90.0f, 777u);
        const auto m_noisy = cv.matches(c1_noisy.data(), c1_noisy.size(), 60.0f);
        std::printf("  SAME %-8s rep=%.3f(%d) | cmd1=%.3f(%d) | cmd2=%.3f(%d) | cmd1(-8dB+noise)=%.3f(%d)\n",
                    sets[i].id, m_rep.similarity, m_rep.matched ? 1 : 0,
                    m_c1.similarity, m_c1.matched ? 1 : 0,
                    m_c2.similarity, m_c2.matched ? 1 : 0,
                    m_noisy.similarity, m_noisy.matched ? 1 : 0);
        same_rep_ok += m_rep.matched ? 1 : 0;
        same_cmd_tot += 2;
        same_cmd_ok += (m_c1.matched ? 1 : 0) + (m_c2.matched ? 1 : 0);

        for (size_t j = 0; j < sets.size(); ++j) {
            if (i == j) continue;
            const auto mo_rep = cv.matches(sets[j].repeat_wake.data(), sets[j].repeat_wake.size(), 0.0f, true);
            const auto mo_c1 = cv.matches(sets[j].cmd1.data(), sets[j].cmd1.size(), 0.0f);
            const auto mo_c2 = cv.matches(sets[j].cmd2.data(), sets[j].cmd2.size(), 0.0f);
            std::printf("  DIFF %-8s rep=%.3f(%d) | cmd1=%.3f(%d) | cmd2=%.3f(%d)\n",
                        sets[j].id, mo_rep.similarity, mo_rep.matched ? 1 : 0,
                        mo_c1.similarity, mo_c1.matched ? 1 : 0,
                        mo_c2.similarity, mo_c2.matched ? 1 : 0);
            ++diff_rep_tot;
            diff_rep_rej += !mo_rep.matched ? 1 : 0;
            diff_cmd_tot += 2;
            diff_cmd_rej += (!mo_c1.matched ? 1 : 0) + (!mo_c2.matched ? 1 : 0);
        }

        // Потоковая проверка feed(): своя фраза, чужая (того же пола) и подмена на ходу!
        size_t other_idx = (i + 1) % sets.size();
        const auto group = [](const std::string& id) { return id == "irina_ru" || id == "zira_en"; };
        for (size_t j = 1; j < sets.size(); ++j) {
            const size_t candidate = (i + j) % sets.size();
            if (group(sets[candidate].id) == group(sets[i].id)) { other_idx = candidate; break; }
        }

        auto stream_pct = [&](const std::vector<int16_t>& pcm, int& va_frames) -> double {
            cv.reset_segment();
            std::vector<int16_t> out;
            size_t acc = 0;
            va_frames = 0;
            for (size_t off = 0; off + 320 <= pcm.size(); off += 320) {
                auto fr = cv.feed(pcm.data() + off, 320, 0.0f, out);
                acc += out.size();
                if (fr.voice_activity) ++va_frames;
            }
            return 100.0 * static_cast<double>(acc) / static_cast<double>(std::max<size_t>(1, pcm.size()));
        };
        int own_va = 0, oth_va = 0;
        const double own_p = stream_pct(sets[i].cmd1, own_va);
        const double oth_p = stream_pct(sets[other_idx].cmd1, oth_va);
        int frames = 0;
        const double own_second = stream_pct(sets[i].cmd2, frames);
        std::printf("  COVERAGE %s: %.0f%% / %.0f%%\n", sets[i].id, own_p, own_second);
        for (size_t j = 0; j < sets.size(); ++j) {
            if (i == j) continue;
            for (auto sample : {&sets[j].cmd1, &sets[j].cmd2}) {
                const double passed = stream_pct(*sample, frames);
                ++streams_other;
                if (!frames && !passed) ++streams_rejected;
                else std::printf("  FOREIGN %s -> %s: %.0f%%, active=%d\n", sets[j].id, sets[i].id, passed, frames);
            }
        }

        // Проверка подмены на ходу: своя cmd1 -> без паузы чужая cmd1 (другого голоса).
        cv.reset_segment();
        const auto stitched = concat_pcm({&sets[i].cmd1, &sets[other_idx].cmd1});
        const size_t sw_at = sets[i].cmd1.size();
        int sw_ms = -1;
        size_t leak = 0;
        std::vector<int16_t> out;
        for (size_t off = 0; off + 320 <= stitched.size(); off += 320) {
            auto fr = cv.feed(stitched.data() + off, 320, 0.0f, out);
            if (off >= sw_at) {
                if (fr.switched_mid_segment && sw_ms < 0) sw_ms = static_cast<int>((off + 320 - sw_at) / 16);
                leak += out.size();
            }
        }
        std::printf("  STREAM own(%s)=%.0f%%(va=%d) | other_same_gender(%s)=%.0f%%(va=%d) | switch=%d ms (leak=%zu ms)\n",
                    sets[i].id, own_p, own_va, sets[other_idx].id, oth_p, oth_va, sw_ms, leak / 16);
    }

    std::printf("\nПоток: полностью отсечены %d из %d посторонних фраз.\n", streams_rejected, streams_other);
    std::printf("\n=== Итого TTS: команды свои=%d/%d (%.1f%%), чужие отсечены=%d/%d (%.1f%%) | повтор имени: свои=%d/%zu, чужие отсечены=%d/%d (%.1f%%) ===\n",
                same_cmd_ok, same_cmd_tot, 100.0 * same_cmd_ok / std::max(1, same_cmd_tot),
                diff_cmd_rej, diff_cmd_tot, 100.0 * diff_cmd_rej / std::max(1, diff_cmd_tot),
                same_rep_ok, sets.size(),
                diff_rep_rej, diff_rep_tot, 100.0 * diff_rep_rej / std::max(1, diff_rep_tot));
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3 && std::string(argv[1]) == "--tts-only") {
        return run_tts_evaluation(argv[2]);
    }
    run_unit_tests();
    if (argc >= 3 && std::string(argv[1]) == "--tts-dir") {
        return run_tts_evaluation(argv[2]);
    }
    std::printf("Все unit-тесты CallerVoice пройдены успешно.\n");
    return 0;
}
