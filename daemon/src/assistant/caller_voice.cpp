#include "assistant/caller_voice.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace openstation {
namespace {

constexpr float kPi = 3.14159265358979323846f;
// Длина окна анализа (30 мс при 16 кГц) и размер БПФ.
constexpr size_t kFrameWin = 480;
constexpr size_t kFftSize = 512;
constexpr size_t kFftBins = kFftSize / 2 + 1;
// Число мел-фильтров (100..7600 Гц), MFCC (без C0) и порядок LPC/LPCC.
constexpr size_t kNumMel = 32;
constexpr size_t kNumMfcc = 16;
constexpr size_t kLpcOrder = 16;
constexpr size_t kHiMelBegin = 14;
constexpr size_t kMaxMelBins = 24;

// Границы YIN-поиска основного тона F0 (~75..500 Гц).
constexpr int kYinWin = 260;
constexpr int kYinTauMin = 32;
constexpr int kYinTauMax = 213;

// Минимальные длины вокализованных окон и ёмкости фиксированных колец.
constexpr int kMinEnrollVoicedFrames = 12;
constexpr int kMinMatchVoicedFrames = 10;
constexpr int kMinStreamDecisionVoiced = 12;
constexpr int kMaxStreamDecisionVoiced = 48;
constexpr size_t kSwitchWindowVoiced = 36;
constexpr size_t kFastTailVoiced = 10;
constexpr size_t kMaxScoreWindow = 64;

// Откалиброванные пороги сходства и уверенности.
constexpr float kMinEnrollConfidence = 0.45f;
constexpr float kMinDecisionConfidence = 0.42f;
constexpr float kMatchThreshold = 0.60f;
constexpr float kRepeatNameThreshold = 0.70f;
constexpr float kAcceptThreshold = 0.53f;
constexpr float kFastRejectThreshold = 0.23f;
constexpr float kKeepThreshold = 0.42f;
constexpr float kHardRejectThreshold = 0.33f;
constexpr float kReacceptThreshold = 0.63f;

// Переводит частоту из Гц в шкалу Мел и обратно.
float hz_to_mel(float hz) { return 2595.0f * std::log10(1.0f + hz / 700.0f); }
float mel_to_hz(float mel) { return 700.0f * (std::pow(10.0f, mel / 2595.0f) - 1.0f); }

// Фиксированный треугольный мел-фильтр без динамической памяти.
struct MelFilter {
    uint16_t bin_begin = 0;
    uint16_t bin_count = 0;
    std::array<float, kMaxMelBins> weights{};
};

// Предвычисленные read-only таблицы окна Ханна, БПФ, мел-банка, DCT-II и LPC.
struct DspTables {
    std::array<float, kFrameWin> hann{};
    std::array<uint16_t, kFftSize> bit_rev{};
    std::array<float, kFftSize / 2> twiddle_re{};
    std::array<float, kFftSize / 2> twiddle_im{};
    std::array<MelFilter, kNumMel> mel_filters{};
    std::array<std::array<float, kNumMel>, kNumMfcc> dct{};
    std::array<float, kLpcOrder + 1> lag_win{};
    std::array<float, kNumMel> mel_weights{};

    // Заполняет таблицы однократно при первом обращении.
    DspTables() {
        for (size_t i = 0; i < kFrameWin; ++i) {
            hann[i] = 0.5f * (1.0f - std::cos(2.0f * kPi * static_cast<float>(i) /
                                              static_cast<float>(kFrameWin - 1)));
        }
        for (size_t i = 0; i < kFftSize; ++i) {
            unsigned rev = 0;
            for (unsigned b = 0; b < 9u; ++b) {
                if ((i >> b) & 1u) rev |= (1u << (8u - b));
            }
            bit_rev[i] = static_cast<uint16_t>(rev);
        }
        for (size_t k = 0; k < kFftSize / 2; ++k) {
            const float ang = -2.0f * kPi * static_cast<float>(k) / static_cast<float>(kFftSize);
            twiddle_re[k] = std::cos(ang);
            twiddle_im[k] = std::sin(ang);
        }

        const float mel_min = hz_to_mel(100.0f);
        const float mel_max = hz_to_mel(7600.0f);
        std::array<float, kNumMel + 2> edges{};
        for (size_t m = 0; m < edges.size(); ++m) {
            edges[m] = mel_to_hz(mel_min + (mel_max - mel_min) *
                                 static_cast<float>(m) / static_cast<float>(kNumMel + 1));
        }
        const float bin_hz = static_cast<float>(CallerVoice::kSampleRate) / static_cast<float>(kFftSize);
        for (size_t m = 0; m < kNumMel; ++m) {
            const float f0 = edges[m], f1 = edges[m + 1], f2 = edges[m + 2];
            size_t b0 = std::min<size_t>(static_cast<size_t>(std::floor(f0 / bin_hz)), kFftBins - 1);
            size_t b1 = std::min<size_t>(static_cast<size_t>(std::ceil(f2 / bin_hz)) + 1, kFftBins);
            if (b1 <= b0) b1 = std::min(b0 + 1, kFftBins);
            if (b1 - b0 > kMaxMelBins) b1 = b0 + kMaxMelBins;

            auto& flt = mel_filters[m];
            flt.bin_begin = static_cast<uint16_t>(b0);
            flt.bin_count = static_cast<uint16_t>(b1 - b0);
            float w_sum = 0.0f;
            for (size_t b = b0; b < b1; ++b) {
                const float f = static_cast<float>(b) * bin_hz;
                float w = 0.0f;
                if (f >= f0 && f <= f1 && f1 > f0) w = (f - f0) / (f1 - f0);
                else if (f > f1 && f <= f2 && f2 > f1) w = (f2 - f) / (f2 - f1);
                flt.weights[b - b0] = w;
                w_sum += w;
            }
            if (w_sum < 1e-6f) {
                flt.bin_begin = static_cast<uint16_t>(
                    std::min<size_t>(static_cast<size_t>(std::lround(f1 / bin_hz)), kFftBins - 1));
                flt.bin_count = 1;
                flt.weights[0] = 1.0f;
            } else {
                for (size_t i = 0; i < flt.bin_count; ++i) flt.weights[i] /= w_sum;
            }
        }

        const float dct_scale = std::sqrt(2.0f / static_cast<float>(kNumMel));
        for (size_t c = 0; c < kNumMfcc; ++c) {
            for (size_t m = 0; m < kNumMel; ++m) {
                dct[c][m] = dct_scale * std::cos(
                    kPi * static_cast<float>(c + 1) * (static_cast<float>(m) + 0.5f) /
                    static_cast<float>(kNumMel));
            }
        }

        lag_win[0] = 1.0005f;
        const float bw = 2.0f * kPi * 60.0f / static_cast<float>(CallerVoice::kSampleRate);
        for (size_t k = 1; k <= kLpcOrder; ++k) {
            const float x = bw * static_cast<float>(k);
            lag_win[k] = std::exp(-0.5f * x * x);
        }
        // Пониженный вес на F1-полосы (0..9), повышенный на тембральные (10..31).
        for (size_t m = 0; m < kNumMel; ++m) {
            mel_weights[m] = (m < 10) ? 0.65f : 1.15f;
        }
    }
};

// Возвращает синглтон предвычисленных DSP-таблиц.
const DspTables& dsp_tables() {
    static const DspTables tables;
    return tables;
}

// Выполняет in-place radix-2 БПФ на 512 точек.
void fft_512(std::array<float, kFftSize>& re, std::array<float, kFftSize>& im,
             const DspTables& tbl) {
    for (size_t i = 0; i < kFftSize; ++i) {
        const size_t j = tbl.bit_rev[i];
        if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (size_t len = 2; len <= kFftSize; len <<= 1u) {
        const size_t half = len >> 1u;
        const size_t step = kFftSize / len;
        for (size_t base = 0; base < kFftSize; base += len) {
            size_t tw = 0;
            for (size_t k = 0; k < half; ++k, tw += step) {
                const float wr = tbl.twiddle_re[tw], wi = tbl.twiddle_im[tw];
                const size_t u = base + k, v = u + half;
                const float tr = wr * re[v] - wi * im[v];
                const float ti = wr * im[v] + wi * re[v];
                re[v] = re[u] - tr; im[v] = im[u] - ti;
                re[u] += tr; im[u] += ti;
            }
        }
    }
}

// Вычисляет коэффициенты LPCC порядка kLpcOrder по оконному сигналу xw.
bool compute_lpcc(const std::array<float, kFrameWin>& xw, const DspTables& tbl,
                  std::array<float, kLpcOrder>& out_lpcc) {
    std::array<float, kLpcOrder + 1> r{};
    for (size_t lag = 0; lag <= kLpcOrder; ++lag) {
        double acc = 0.0;
        const size_t lim = kFrameWin - lag;
        for (size_t i = 0; i < lim; ++i) acc += static_cast<double>(xw[i]) * xw[i + lag];
        r[lag] = static_cast<float>(acc) * tbl.lag_win[lag];
    }
    if (r[0] < 1e-6f) { out_lpcc.fill(0.0f); return false; }

    std::array<float, kLpcOrder + 1> a{}, prev_a{};
    float err = r[0];
    size_t valid_order = 0;
    for (size_t m = 1; m <= kLpcOrder; ++m) {
        float acc = r[m];
        for (size_t j = 1; j < m; ++j) acc += prev_a[j] * r[m - j];
        if (err <= 1e-9f) break;
        const float km = -acc / err;
        if (!std::isfinite(km) || std::fabs(km) >= 0.998f) break;
        a[m] = km;
        for (size_t j = 1; j < m; ++j) a[j] = prev_a[j] + km * prev_a[m - j];
        err *= (1.0f - km * km);
        prev_a = a;
        valid_order = m;
    }
    if (valid_order < 8) { out_lpcc.fill(0.0f); return false; }

    std::array<float, kLpcOrder + 1> c{};
    for (size_t m = 1; m <= kLpcOrder; ++m) {
        float val = (m <= valid_order) ? -prev_a[m] : 0.0f;
        for (size_t j = 1; j < m; ++j) {
            if (m - j <= valid_order) {
                val -= (static_cast<float>(j) / static_cast<float>(m)) * c[j] * prev_a[m - j];
            }
        }
        c[m] = std::clamp(val, -6.0f, 6.0f);
        out_lpcc[m - 1] = c[m];
    }
    return true;
}

// Компактный вектор признаков одного вокализованного фрейма.
struct VoicedFrame {
    std::array<float, kNumMel> norm_mel{};
    std::array<float, kNumMfcc> mfcc{};
    std::array<float, kLpcOrder> lpcc{};
    float log_f0 = 0.0f;
    float clarity = 0.0f;
    float weight = 1.0f;
};

// Фиксированный кольцевой буфер вокализованных фреймов без динамических аллокаций.
template <size_t Cap>
struct VoicedRing {
    std::array<VoicedFrame, Cap> items{};
    size_t head = 0;
    size_t count = 0;

    // Очищает буфер без освобождения памяти.
    void clear() { head = 0; count = 0; }

    // Добавляет фрейм f, вытесняя самый старый при переполнении.
    void push(const VoicedFrame& f) {
        items[head] = f;
        head = (head + 1) % Cap;
        if (count < Cap) ++count;
    }

    // Возвращает i-й элемент от самого старого (0) к новейшему (count - 1).
    const VoicedFrame& at(size_t i) const {
        return items[(head + Cap - count + i) % Cap];
    }
};

// Результат анализа одного 30-мс окна.
struct FrameAnalysis {
    bool is_speech = false;
    bool is_voiced = false;
    float rms = 0.0f;
    VoicedFrame voiced{};
};

// Извлекает признаки речи, pitch YIN (с шагом j+=2), лог-мел, MFCC и LPCC из 30-мс окна.
FrameAnalysis analyze_window(const std::array<float, kFrameWin>& raw_win,
                             float noise_rms, const DspTables& tbl) {
    FrameAnalysis out{};

    double mean_acc = 0.0;
    for (float v : raw_win) mean_acc += static_cast<double>(v);
    const float mean = static_cast<float>(mean_acc / static_cast<double>(kFrameWin));

    std::array<float, kFrameWin> w{};
    double energy = 0.0;
    int zc = 0;
    for (size_t i = 0; i < kFrameWin; ++i) {
        const float v = raw_win[i] - mean;
        w[i] = v;
        energy += static_cast<double>(v) * v;
        if (i > 0 && ((w[i - 1] >= 0.0f) != (v >= 0.0f))) ++zc;
    }
    const float rms = static_cast<float>(std::sqrt(energy / static_cast<double>(kFrameWin)));
    out.rms = rms;

    const float eff_noise = std::max(0.0f, noise_rms);
    if (rms < std::max(75.0f, eff_noise * 1.85f + 22.0f)) return out;
    out.is_speech = true;

    if (static_cast<float>(zc) / static_cast<float>(kFrameWin - 1) > 0.36f) return out;

    // Ускоренный YIN CMND (шаг 2 внутри суммы разностей сохраняет точность F0 и вдвое быстрее).
    std::array<float, kYinTauMax + 1> cmnd{};
    cmnd[0] = 1.0f;
    float running_sum = 0.0f;
    for (int tau = 1; tau <= kYinTauMax; ++tau) {
        float diff_sum = 0.0f;
        for (int j = 0; j < kYinWin; j += 2) {
            const float df = w[static_cast<size_t>(j)] - w[static_cast<size_t>(j + tau)];
            diff_sum += df * df;
        }
        running_sum += diff_sum;
        cmnd[static_cast<size_t>(tau)] = (running_sum > 1e-6f)
            ? (diff_sum * static_cast<float>(tau) / running_sum) : 1.0f;
    }

    int best_tau = -1;
    for (int tau = kYinTauMin; tau < kYinTauMax; ++tau) {
        if (cmnd[static_cast<size_t>(tau)] < 0.22f) {
            while (tau + 1 <= kYinTauMax &&
                   cmnd[static_cast<size_t>(tau + 1)] < cmnd[static_cast<size_t>(tau)]) {
                ++tau;
            }
            best_tau = tau;
            break;
        }
    }
    if (best_tau < 0) {
        int min_tau = kYinTauMin;
        for (int tau = kYinTauMin + 1; tau <= kYinTauMax; ++tau) {
            if (cmnd[static_cast<size_t>(tau)] < cmnd[static_cast<size_t>(min_tau)]) min_tau = tau;
        }
        if (cmnd[static_cast<size_t>(min_tau)] >= 0.40f) return out;
        const bool local_min =
            (min_tau == kYinTauMin ||
             cmnd[static_cast<size_t>(min_tau)] <= cmnd[static_cast<size_t>(min_tau - 1)]) &&
            (min_tau == kYinTauMax ||
             cmnd[static_cast<size_t>(min_tau)] <= cmnd[static_cast<size_t>(min_tau + 1)]);
        if (!local_min) return out;
        best_tau = min_tau;
    }

    float tau_ref = static_cast<float>(best_tau);
    if (best_tau > kYinTauMin && best_tau < kYinTauMax) {
        const float s0 = cmnd[static_cast<size_t>(best_tau - 1)];
        const float s1 = cmnd[static_cast<size_t>(best_tau)];
        const float s2 = cmnd[static_cast<size_t>(best_tau + 1)];
        const float denom = s0 - 2.0f * s1 + s2;
        if (denom > 1e-6f) tau_ref += std::clamp(0.5f * (s0 - s2) / denom, -0.5f, 0.5f);
    }
    const float f0 = static_cast<float>(CallerVoice::kSampleRate) / tau_ref;
    if (f0 < 75.0f || f0 > 480.0f) return out;
    const float clarity = std::clamp(1.0f - cmnd[static_cast<size_t>(best_tau)], 0.0f, 1.0f);
    if (clarity < 0.60f) return out;

    // Предыскажение + окно Ханна для FFT-512 и LPC-16.
    std::array<float, kFrameWin> xw{};
    xw[0] = (w[0] * 0.03f) * tbl.hann[0];
    for (size_t i = 1; i < kFrameWin; ++i) xw[i] = (w[i] - 0.97f * w[i - 1]) * tbl.hann[i];

    std::array<float, kFftSize> re{}, im{};
    std::memcpy(re.data(), xw.data(), kFrameWin * sizeof(float));
    fft_512(re, im, tbl);

    std::array<float, kFftBins> mag2{};
    for (size_t k = 0; k < kFftBins; ++k) mag2[k] = re[k] * re[k] + im[k] * im[k];

    std::array<float, kNumMel> log_mel{};
    float mel_mean = 0.0f;
    for (size_t m = 0; m < kNumMel; ++m) {
        const auto& flt = tbl.mel_filters[m];
        float acc = 0.0f;
        for (size_t i = 0; i < flt.bin_count; ++i) acc += mag2[flt.bin_begin + i] * flt.weights[i];
        log_mel[m] = std::log(acc + 1e-6f);
        mel_mean += log_mel[m];
    }
    mel_mean /= static_cast<float>(kNumMel);

    VoicedFrame vf{};
    vf.log_f0 = std::log2(f0 / 150.0f);
    vf.clarity = clarity;
    for (size_t m = 0; m < kNumMel; ++m) vf.norm_mel[m] = log_mel[m] - mel_mean;
    if (!compute_lpcc(xw, tbl, vf.lpcc)) return out;
    for (size_t c = 0; c < kNumMfcc; ++c) {
        float acc = 0.0f;
        for (size_t m = 0; m < kNumMel; ++m) acc += vf.norm_mel[m] * tbl.dct[c][m];
        vf.mfcc[c] = acc;
    }

    const float snr_db = 20.0f * std::log10((rms + 1.0f) / (std::max(eff_noise, 25.0f) + 1.0f));
    vf.weight = clarity * std::clamp((snr_db - 2.0f) / 14.0f, 0.25f, 1.0f);
    out.is_voiced = true;
    out.voiced = vf;
    return out;
}

// Вычисляет медиану и IQR массива buf[0..n) на месте без выделения памяти.
void median_iqr_inplace(float* buf, size_t n, float& median, float& iqr) {
    if (n == 0) { median = 0.0f; iqr = 0.0f; return; }
    std::sort(buf, buf + n);
    median = (n & 1u) ? buf[n / 2] : 0.5f * (buf[n / 2 - 1] + buf[n / 2]);
    iqr = std::max(0.0f, buf[(3 * n) / 4] - buf[n / 4]);
}

// Вычисляет неотрицательное косинусное сходство подвектора [lo, hi).
template <size_t N>
float pos_cos_range(const std::array<float, N>& a, const std::array<float, N>& b,
                    size_t lo, size_t hi) {
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (size_t i = lo; i < hi; ++i) {
        dot += static_cast<double>(a[i]) * b[i];
        na += static_cast<double>(a[i]) * a[i];
        nb += static_cast<double>(b[i]) * b[i];
    }
    const double denom = std::sqrt(na * nb);
    return (denom > 1e-9) ? static_cast<float>(std::clamp(dot / denom, 0.0, 1.0)) : 0.0f;
}

// Вычисляет RMS-расстояние L2 подвектора [lo, hi).
template <size_t N>
float rms_l2_range(const std::array<float, N>& a, const std::array<float, N>& b,
                   size_t lo, size_t hi) {
    double sum = 0.0;
    for (size_t i = lo; i < hi; ++i) {
        const double d = static_cast<double>(a[i] - b[i]);
        sum += d * d;
    }
    return static_cast<float>(std::sqrt(sum / static_cast<double>(std::max<size_t>(1, hi - lo))));
}

// Вычисляет взвешенное RMS-расстояние по всей длине массива.
template <size_t N>
float weighted_rms_l2(const std::array<float, N>& a, const std::array<float, N>& b,
                      const std::array<float, N>& w) {
    double sum = 0.0, w_sum = 0.0;
    for (size_t i = 0; i < N; ++i) {
        const double d = static_cast<double>(a[i] - b[i]);
        sum += static_cast<double>(w[i]) * d * d;
        w_sum += static_cast<double>(w[i]);
    }
    return static_cast<float>(std::sqrt(sum / std::max(w_sum, 1e-6)));
}

// Оперативный эталон тембра инициатора (строго в RAM, ~280 байт).
struct Voiceprint {
    bool valid = false;
    int voiced_frames = 0;
    float confidence = 0.0f;
    std::array<float, kNumMel> mean_mel{};
    std::array<float, kNumMfcc> mean_mfcc{};
    std::array<float, kLpcOrder> mean_lpcc{};
    float median_log_f0 = 0.0f;
    float iqr_log_f0 = 0.0f;
    float median_f0_hz = 0.0f;

    // Безопасно затирает эталон в оперативной памяти.
    void wipe() {
        *this = Voiceprint{};
    }
};

// Сравнивает n вокализованных фреймов (доступных через get_frame(i)) с эталоном ref без аллокаций.
template <typename Getter>
std::pair<float, float> score_voiced_indexed(size_t n, Getter&& get_frame,
                                             const Voiceprint& ref, const DspTables& tbl) {
    if (!ref.valid || n == 0) return {0.0f, 0.0f};

    std::array<float, kNumMel> mean_mel{};
    std::array<float, kNumMfcc> mean_mfcc{};
    std::array<float, kLpcOrder> mean_lpcc{};
    std::array<float, kMaxScoreWindow> f0_buf{};
    size_t f0_cnt = 0;
    float w_total = 0.0f, clarity_sum = 0.0f;

    for (size_t idx = 0; idx < n; ++idx) {
        const VoicedFrame& f = get_frame(idx);
        const float w = std::max(0.1f, f.weight);
        w_total += w;
        clarity_sum += f.clarity;
        if (f0_cnt < kMaxScoreWindow) f0_buf[f0_cnt++] = f.log_f0;
        for (size_t i = 0; i < kNumMel; ++i) mean_mel[i] += f.norm_mel[i] * w;
        for (size_t i = 0; i < kNumMfcc; ++i) mean_mfcc[i] += f.mfcc[i] * w;
        for (size_t i = 0; i < kLpcOrder; ++i) mean_lpcc[i] += f.lpcc[i] * w;
    }
    const float inv_w = 1.0f / std::max(w_total, 1e-6f);
    for (float& v : mean_mel) v *= inv_w;
    for (float& v : mean_mfcc) v *= inv_w;
    for (float& v : mean_lpcc) v *= inv_w;

    // 1. Диктороспецифичные MFCC (C4..C16) и LPCC (L3..L14) без фонетических низших компонент.
    const float s_mfcc = 0.52f * std::exp(-0.55f * rms_l2_range(mean_mfcc, ref.mean_mfcc, 3, 16)) +
                         0.48f * pos_cos_range(mean_mfcc, ref.mean_mfcc, 3, 16);
    const float s_lpcc = 0.52f * std::exp(-4.8f * rms_l2_range(mean_lpcc, ref.mean_lpcc, 2, 14)) +
                         0.48f * pos_cos_range(mean_lpcc, ref.mean_lpcc, 2, 14);
    // 2. Взвешенная лог-мел огибающая и верхнечастотный профиль (~1.5..7.6 кГц).
    const float s_mel = 0.65f * std::exp(-0.58f * weighted_rms_l2(mean_mel, ref.mean_mel, tbl.mel_weights)) +
                        0.35f * pos_cos_range(mean_mel, ref.mean_mel, kHiMelBegin, kNumMel);

    // Тембр оценивается полностью независимо от F0: одинаковая высота не авторизует постороннего.
    const float timbre = 0.38f * s_mfcc + 0.34f * s_lpcc + 0.28f * s_mel;

    // 3. Мультипликативный высотный шлюз (допуск интонации ±4.2 полутона, штраф при чужом F0).
    float med_f0 = 0.0f, iqr_f0 = 0.0f;
    median_iqr_inplace(f0_buf.data(), f0_cnt, med_f0, iqr_f0);
    const float df0_st = 12.0f * std::fabs(med_f0 - ref.median_log_f0);
    const float allowed_st = 4.2f + std::min(1.0f, 3.0f * ref.iqr_log_f0);
    float pitch_gate = 1.0f;
    if (df0_st > allowed_st) {
        const float ex = df0_st - allowed_st;
        pitch_gate = 0.22f + 0.78f * std::exp(-0.10f * ex * ex);
    }

    const float similarity = std::clamp(timbre * pitch_gate, 0.0f, 1.0f);
    const float mean_clarity = clarity_sum / static_cast<float>(n);
    const float len_factor = std::min(1.0f, static_cast<float>(n) / 12.0f);
    const float stability = std::clamp(1.0f - std::max(0.0f, 12.0f * iqr_f0 - 6.0f) / 10.0f, 0.25f, 1.0f);
    const float confidence = std::clamp(
        (0.45f * mean_clarity + 0.35f * len_factor + 0.20f * stability) *
        std::min(1.0f, ref.confidence / 0.55f), 0.0f, 0.99f);
    return {similarity, confidence};
}

// Извлекает линейный срез из кольца ring длиной до window_samples до detected_end_sample.
bool extract_ring_slice(const PcmRingView& ring, uint64_t detected_end_sample,
                        size_t window_samples, std::vector<int16_t>& out) {
    out.clear();
    if (!ring.data || ring.capacity == 0 || ring.count == 0 || window_samples == 0) return false;
    const size_t valid_count = std::min(ring.count, ring.capacity);
    const size_t head = ring.head % ring.capacity;

    uint64_t lag = 0;
    if (detected_end_sample > 0) {
        if (detected_end_sample > ring.end_sample) return false;
        lag = ring.end_sample - detected_end_sample;
        if (lag >= valid_count) return false;
    }

    const size_t avail = valid_count - static_cast<size_t>(lag);
    const size_t take = std::min(avail, window_samples);
    if (take < kFrameWin) return false;

    const size_t end_pos = (head + ring.capacity - static_cast<size_t>(lag % ring.capacity)) % ring.capacity;
    const size_t start_pos = (end_pos + ring.capacity - (take % ring.capacity)) % ring.capacity;
    out.reserve(take);
    for (size_t i = 0; i < take; ++i) out.push_back(ring.data[(start_pos + i) % ring.capacity]);
    return true;
}

// Оценивает шумовой пол линейного среза, если внешний noise_rms не задан (<= 0).
float estimate_slice_noise_rms(const int16_t* samples, size_t count) {
    if (!samples || count < kFrameWin) return 30.0f;
    std::vector<float> rms_vals;
    rms_vals.reserve(count / CallerVoice::kHopSamples + 1);
    for (size_t off = 0; off + kFrameWin <= count; off += CallerVoice::kHopSamples) {
        double mean = 0.0, sq = 0.0;
        for (size_t i = 0; i < kFrameWin; ++i) mean += static_cast<double>(samples[off + i]);
        mean /= static_cast<double>(kFrameWin);
        for (size_t i = 0; i < kFrameWin; ++i) {
            const double v = static_cast<double>(samples[off + i]) - mean;
            sq += v * v;
        }
        rms_vals.push_back(static_cast<float>(std::sqrt(sq / static_cast<double>(kFrameWin))));
    }
    if (rms_vals.empty()) return 30.0f;
    std::sort(rms_vals.begin(), rms_vals.end());
    const float p15 = rms_vals[rms_vals.size() * 15 / 100];
    const float p85 = rms_vals[rms_vals.size() * 85 / 100];
    if (p85 > 120.0f && p15 > 0.35f * p85) return std::min(p15 * 0.25f, 80.0f);
    return std::clamp(p15, 20.0f, 1200.0f);
}

// В эталон попадает только последний речевой фрагмент: предыдущий разговор в комнате
// не может служить заменой слишком короткому или неразборчивому имени.
std::vector<VoicedFrame> extract_slice_voiced(const int16_t* samples, size_t count,
                                              float noise_rms, const DspTables& tbl) {
    std::vector<VoicedFrame> selected;
    if (!samples || count < kFrameWin) return selected;

    // Ограничиваем анализ максимум 4 секундами с конца, не обрезая речь при тишине в хвосте.
    constexpr size_t kHardSliceLimit = 4 * CallerVoice::kSampleRate;
    if (count > kHardSliceLimit) {
        samples += (count - kHardSliceLimit);
        count = kHardSliceLimit;
    }
    const float eff_noise = (noise_rms > 0.0f) ? noise_rms : estimate_slice_noise_rms(samples, count);

    int silent_gap_hops = 0;
    std::array<float, kFrameWin> win{};

    for (size_t off = 0; off + kFrameWin <= count; off += CallerVoice::kHopSamples) {
        for (size_t i = 0; i < kFrameWin; ++i) win[i] = static_cast<float>(samples[off + i]);
        const FrameAnalysis fa = analyze_window(win, eff_noise, tbl);
        if (!fa.is_speech) {
            ++silent_gap_hops;
            continue;
        }
        // Пауза >= 220 мс (22 шага) отделяет предшествующую фоновую речь от слова активации.
        if (silent_gap_hops >= 22) selected.clear();
        silent_gap_hops = 0;
        if (fa.is_voiced) selected.push_back(fa.voiced);
    }
    return selected;
}

} // namespace

// Внутренняя реализация состояния и потокового автомата без аллокаций на 10-мс шаге.
struct CallerVoice::Impl {
    enum class SegState { Idle = 0, Collecting = 1, Accepted = 2, Rejected = 3 };

    CallerVoiceConfig cfg{};
    Voiceprint voiceprint{};
    CallerVoiceStats stats{};

    // Кольцевое окно 30 мс для потокового анализа шагом 10 мс.
    std::array<float, kFrameWin> analysis_ring{};
    size_t analysis_head = 0;
    size_t analysis_fill = 0;
    // Фиксированный остаток входных сэмплов (< kHopSamples) для некратных размеров count.
    std::array<int16_t, kHopSamples> rem_buf{};
    size_t rem_count = 0;
    // Фиксированный пре-ролл (20 мс) тишины перед началом слова.
    std::array<int16_t, kHopSamples * 2> pre_speech{};
    size_t pre_fill = 0;
    // Предвыделенные буферы удержания начала фразы и спорного стыка при подмене.
    std::vector<int16_t> onset_pcm;
    std::vector<int16_t> suspect_pcm;

    SegState seg_state = SegState::Idle;
    int silence_hops = 0;
    int foreign_ms = 0;
    int reaccept_good_hops = 0;
    float adaptive_noise_rms = 35.0f;
    bool have_adaptive_noise = false;

    VoicedRing<kMaxStreamDecisionVoiced> collecting_voiced{};
    VoicedRing<kSwitchWindowVoiced> active_recent{};
    VoicedRing<kSwitchWindowVoiced> rejected_recent{};

    // Проверяет границы конфигурации и однократно резервирует буферы PCM.
    explicit Impl(const CallerVoiceConfig& c) : cfg(c) {
        cfg.enroll_window_ms = std::clamp(cfg.enroll_window_ms, 500, 2500);
        cfg.onset_buffer_ms = std::clamp(cfg.onset_buffer_ms, 180, 800);
        cfg.segment_hangover_ms = std::clamp(cfg.segment_hangover_ms, 100, 1000);
        cfg.mid_switch_reject_ms = std::clamp(cfg.mid_switch_reject_ms, 80, 600);
        onset_pcm.reserve(static_cast<size_t>(cfg.onset_buffer_ms) * 16U + kNominalFrameSamples);
        suspect_pcm.reserve(max_onset_samples() + kNominalFrameSamples);
    }

    // Сбрасывает текущий сегмент и потоковые буферы без потери эталона и счётчиков.
    void reset_segment_state() {
        analysis_ring.fill(0.0f);
        analysis_head = 0;
        analysis_fill = 0;
        rem_count = 0;
        pre_fill = 0;
        onset_pcm.clear();
        suspect_pcm.clear();
        seg_state = SegState::Idle;
        silence_hops = 0;
        foreign_ms = 0;
        reaccept_good_hops = 0;
        collecting_voiced.clear();
        active_recent.clear();
        rejected_recent.clear();
        adaptive_noise_rms = 35.0f;
        have_adaptive_noise = false;
    }

    // Сохраняет последние 20 мс тишины в фиксированном пре-ролле.
    void push_pre_speech(const int16_t* hop) {
        if (pre_fill < kHopSamples * 2) {
            std::memcpy(pre_speech.data() + pre_fill, hop, kHopSamples * sizeof(int16_t));
            pre_fill += kHopSamples;
        } else {
            std::memmove(pre_speech.data(), pre_speech.data() + kHopSamples,
                         kHopSamples * sizeof(int16_t));
            std::memcpy(pre_speech.data() + kHopSamples, hop, kHopSamples * sizeof(int16_t));
        }
    }

    // Возвращает максимальную ёмкость буфера начала фразы в сэмплах.
    size_t max_onset_samples() const { return static_cast<size_t>(cfg.onset_buffer_ms) * 16U; }

    // Добавляет 10-мс блок в onset_pcm в пределах max_onset_samples().
    void push_onset(const int16_t* hop) {
        const size_t cap = max_onset_samples();
        if (onset_pcm.size() + kHopSamples > cap) {
            const size_t drop = onset_pcm.size() + kHopSamples - cap;
            onset_pcm.erase(onset_pcm.begin(), onset_pcm.begin() + static_cast<ptrdiff_t>(drop));
        }
        onset_pcm.insert(onset_pcm.end(), hop, hop + kHopSamples);
    }

    // Сводка обработки одного 10-мс шага.
    struct HopStep {
        CallerFeedDecision decision = CallerFeedDecision::Silence;
        bool voice_activity = false;
        bool switched = false;
        bool scored = false;
        float similarity = 0.0f;
        float confidence = 0.0f;
    };

    // Выполняет один 10-мс шаг потокового конечного автомата без heap-аллокаций.
    HopStep process_hop(const int16_t* hop, float noise_rms, std::vector<int16_t>& out_pcm) {
        HopStep step{};
        const auto& tbl = dsp_tables();

        for (size_t i = 0; i < kHopSamples; ++i) {
            const float s = static_cast<float>(hop[i]);
            if (analysis_fill < kFrameWin) analysis_ring[analysis_fill++] = s;
            else {
                analysis_ring[analysis_head] = s;
                if (++analysis_head >= kFrameWin) analysis_head = 0;
            }
        }
        if (analysis_fill < kFrameWin) {
            push_pre_speech(hop);
            step.decision = CallerFeedDecision::Silence;
            return step;
        }

        std::array<float, kFrameWin> win{};
        for (size_t i = 0; i < kFrameWin; ++i) win[i] = analysis_ring[(analysis_head + i) % kFrameWin];

        const float eff_noise = (noise_rms > 0.0f) ? noise_rms : adaptive_noise_rms;
        const FrameAnalysis fa = analyze_window(win, eff_noise, tbl);

        if (noise_rms <= 0.0f && !fa.is_speech) {
            if (!have_adaptive_noise) {
                adaptive_noise_rms = std::clamp(fa.rms, 20.0f, 800.0f);
                have_adaptive_noise = true;
            } else {
                const float alpha = (fa.rms < adaptive_noise_rms) ? 0.15f : 0.02f;
                adaptive_noise_rms = std::clamp(
                    adaptive_noise_rms * (1.0f - alpha) + fa.rms * alpha, 20.0f, 800.0f);
            }
        }

        const int hangover_hops = std::max(10, cfg.segment_hangover_ms / 10);

        if (seg_state == SegState::Idle) {
            if (!fa.is_speech) {
                push_pre_speech(hop);
                step.decision = CallerFeedDecision::Silence;
                return step;
            }
            seg_state = SegState::Collecting;
            silence_hops = 0;
            collecting_voiced.clear();
            onset_pcm.clear();
            if (pre_fill > 0) {
                onset_pcm.insert(onset_pcm.end(), pre_speech.data(), pre_speech.data() + pre_fill);
                pre_fill = 0;
            }
        }

        if (seg_state == SegState::Collecting) {
            push_onset(hop);
            if (fa.is_speech) {
                silence_hops = 0;
                if (fa.is_voiced) collecting_voiced.push(fa.voiced);
            } else {
                ++silence_hops;
            }

            const int n_voiced = static_cast<int>(collecting_voiced.count);
            const bool buffer_full = onset_pcm.size() >= max_onset_samples();
            const bool early_gap = (silence_hops >= 18);

            if (n_voiced >= kMinStreamDecisionVoiced) {
                const auto [sim, conf] = score_voiced_indexed(
                    collecting_voiced.count,
                    [&](size_t i) -> const VoicedFrame& { return collecting_voiced.at(i); },
                    voiceprint, tbl);
                step.scored = true;
                step.similarity = sim;
                step.confidence = conf;

                const bool force = buffer_full || early_gap || n_voiced >= kMaxStreamDecisionVoiced;
                // Один гласный звук слабо характеризует тембр. При пограничной
                // оценке собираем несколько слогов, сохраняя исходное начало фразы.
                const float threshold = (force || n_voiced >= 28) ? kAcceptThreshold : 0.64f;
                const bool accept = conf >= kMinDecisionConfidence && sim >= threshold;
                const bool fast_rej = n_voiced >= 22 && sim <= kFastRejectThreshold;

                if (accept) {
                    out_pcm.insert(out_pcm.end(), onset_pcm.begin(), onset_pcm.end());
                    onset_pcm.clear();
                    suspect_pcm.clear();
                    active_recent.clear();
                    for (size_t i = 0; i < collecting_voiced.count; ++i) {
                        active_recent.push(collecting_voiced.at(i));
                    }
                    collecting_voiced.clear();
                    seg_state = SegState::Accepted;
                    foreign_ms = 0;
                    silence_hops = 0;
                    ++stats.segments_accepted;
                    step.decision = CallerFeedDecision::Accepted;
                    step.voice_activity = fa.is_speech;
                    return step;
                }
                if (fast_rej || force) {
                    onset_pcm.clear();
                    collecting_voiced.clear();
                    rejected_recent.clear();
                    seg_state = early_gap ? SegState::Idle : SegState::Rejected;
                    silence_hops = 0;
                    reaccept_good_hops = 0;
                    ++stats.segments_rejected;
                    step.decision = CallerFeedDecision::Rejected;
                    return step;
                }
            } else if (early_gap || buffer_full) {
                onset_pcm.clear();
                collecting_voiced.clear();
                if (early_gap) {
                    seg_state = SegState::Idle;
                    silence_hops = 0;
                    step.decision = CallerFeedDecision::Silence;
                } else {
                    seg_state = SegState::Rejected;
                    silence_hops = 0;
                    reaccept_good_hops = 0;
                    ++stats.segments_rejected;
                    step.decision = CallerFeedDecision::Rejected;
                }
                return step;
            }
            step.decision = CallerFeedDecision::Pending;
            return step;
        }

        if (seg_state == SegState::Accepted) {
            // Сомнительная речь не должна бесконечно накапливаться или затем
            // попадать в сеть заодно с подтверждённым фрагментом.
            if (suspect_pcm.size() >= max_onset_samples()) {
                suspect_pcm.clear();
                active_recent.clear();
                rejected_recent.clear();
                seg_state = SegState::Rejected;
                foreign_ms = reaccept_good_hops = 0;
                ++stats.mid_segment_switches;
                ++stats.segments_rejected;
                step.decision = CallerFeedDecision::Rejected;
                step.switched = true;
                return step;
            }
            if (!fa.is_speech) {
                ++silence_hops;
                if (silence_hops > hangover_hops) {
                    if (foreign_ms == 0 && !suspect_pcm.empty()) {
                        out_pcm.insert(out_pcm.end(), suspect_pcm.begin(), suspect_pcm.end());
                    }
                    suspect_pcm.clear();
                    active_recent.clear();
                    seg_state = SegState::Idle;
                    foreign_ms = 0;
                    push_pre_speech(hop);
                    step.decision = CallerFeedDecision::Silence;
                    return step;
                }
                if (foreign_ms > 0) {
                    suspect_pcm.insert(suspect_pcm.end(), hop, hop + kHopSamples);
                    step.decision = CallerFeedDecision::Pending;
                } else {
                    out_pcm.insert(out_pcm.end(), hop, hop + kHopSamples);
                    step.decision = CallerFeedDecision::Accepted;
                }
                step.voice_activity = (foreign_ms == 0 && silence_hops <= 6);
                return step;
            }

            silence_hops = 0;
            if (fa.is_voiced) {
                active_recent.push(fa.voiced);
                if (active_recent.count >= kFastTailVoiced) {
                    const size_t tail_off = active_recent.count - kFastTailVoiced;
                    const auto [tail_sim, tail_conf] = score_voiced_indexed(
                        kFastTailVoiced,
                        [&](size_t i) -> const VoicedFrame& { return active_recent.at(tail_off + i); },
                        voiceprint, tbl);
                    const auto [full_sim, full_conf] = score_voiced_indexed(
                        active_recent.count,
                        [&](size_t i) -> const VoicedFrame& { return active_recent.at(i); },
                        voiceprint, tbl);

                    step.scored = true;
                    step.similarity = std::min(tail_sim, full_sim);
                    step.confidence = std::max(tail_conf, full_conf);

                    // При резкой смене тембра длинное окно ещё содержит первый голос.
                    // Не пропускаем целую фразу другого человека, пока окно заполняется.
                    if ((tail_sim < kHardRejectThreshold && tail_conf >= 0.6f) ||
                        (tail_sim < kKeepThreshold && full_sim < kKeepThreshold + 0.04f)) {
                        foreign_ms += 10;
                    } else if (tail_sim >= kKeepThreshold || full_sim > 0.53f) {
                        foreign_ms = std::max(0, foreign_ms - 25);
                    }

                    if (foreign_ms >= cfg.mid_switch_reject_ms) {
                        suspect_pcm.clear();
                        active_recent.clear();
                        rejected_recent.clear();
                        seg_state = SegState::Rejected;
                        foreign_ms = 0;
                        reaccept_good_hops = 0;
                        ++stats.mid_segment_switches;
                        ++stats.segments_rejected;
                        step.decision = CallerFeedDecision::Rejected;
                        step.switched = true;
                        return step;
                    }
                }
            }

            if (foreign_ms > 0) {
                suspect_pcm.insert(suspect_pcm.end(), hop, hop + kHopSamples);
                step.decision = CallerFeedDecision::Pending;
                return step;
            }
            if (!suspect_pcm.empty()) {
                out_pcm.insert(out_pcm.end(), suspect_pcm.begin(), suspect_pcm.end());
                suspect_pcm.clear();
            }
            out_pcm.insert(out_pcm.end(), hop, hop + kHopSamples);
            step.decision = CallerFeedDecision::Accepted;
            step.voice_activity = fa.is_voiced;
            return step;
        }

        // Состояние SegState::Rejected: посторонний голос не продлевает слушание.
        if (!fa.is_speech) {
            ++silence_hops;
            reaccept_good_hops = 0;
            if (silence_hops >= 20) {
                seg_state = SegState::Idle;
                silence_hops = 0;
                rejected_recent.clear();
                push_pre_speech(hop);
                step.decision = CallerFeedDecision::Silence;
                return step;
            }
            step.decision = CallerFeedDecision::Rejected;
            return step;
        }

        silence_hops = 0;
        if (fa.is_voiced) {
            rejected_recent.push(fa.voiced);
            if (rejected_recent.count >= kMinStreamDecisionVoiced) {
                const auto [sim, conf] = score_voiced_indexed(
                    rejected_recent.count,
                    [&](size_t i) -> const VoicedFrame& { return rejected_recent.at(i); },
                    voiceprint, tbl);
                step.scored = true;
                step.similarity = sim;
                step.confidence = conf;
                if (conf >= 0.55f && sim >= kReacceptThreshold) {
                    if (++reaccept_good_hops >= 8) {
                        active_recent = rejected_recent;
                        rejected_recent.clear();
                        suspect_pcm.clear();
                        seg_state = SegState::Accepted;
                        foreign_ms = 0;
                        reaccept_good_hops = 0;
                        ++stats.segments_accepted;
                        out_pcm.insert(out_pcm.end(), hop, hop + kHopSamples);
                        step.decision = CallerFeedDecision::Accepted;
                        step.voice_activity = true;
                        return step;
                    }
                } else {
                    reaccept_good_hops = 0;
                }
            }
        }
        step.decision = CallerFeedDecision::Rejected;
        return step;
    }
};

CallerVoice::CallerVoice() : CallerVoice(CallerVoiceConfig{}) {}

CallerVoice::CallerVoice(const CallerVoiceConfig& cfg)
    : impl_(std::make_unique<Impl>(cfg)) {}

CallerVoice::~CallerVoice() {
    if (impl_) {
        impl_->voiceprint.wipe();
        impl_->reset_segment_state();
    }
}

CallerVoice::CallerVoice(CallerVoice&&) noexcept = default;
CallerVoice& CallerVoice::operator=(CallerVoice&&) noexcept = default;

CallerEnrollResult CallerVoice::enroll(const int16_t* samples, size_t count, float noise_rms) {
    CallerEnrollResult res{};
    impl_->voiceprint.wipe();
    impl_->reset_segment_state();

    const auto& tbl = dsp_tables();
    const auto voiced = extract_slice_voiced(samples, count, noise_rms, tbl);
    if (static_cast<int>(voiced.size()) < kMinEnrollVoicedFrames) {
        ++impl_->stats.enroll_failed;
        return res;
    }

    Voiceprint vp{};
    float w_total = 0.0f, clarity_sum = 0.0f;
    std::vector<float> log_f0s;
    log_f0s.reserve(voiced.size());
    for (const auto& f : voiced) {
        const float w = std::max(0.1f, f.weight);
        w_total += w;
        clarity_sum += f.clarity;
        log_f0s.push_back(f.log_f0);
        for (size_t i = 0; i < kNumMel; ++i) vp.mean_mel[i] += f.norm_mel[i] * w;
        for (size_t i = 0; i < kNumMfcc; ++i) vp.mean_mfcc[i] += f.mfcc[i] * w;
        for (size_t i = 0; i < kLpcOrder; ++i) vp.mean_lpcc[i] += f.lpcc[i] * w;
    }
    const float inv_w = 1.0f / std::max(w_total, 1e-6f);
    for (float& v : vp.mean_mel) v *= inv_w;
    for (float& v : vp.mean_mfcc) v *= inv_w;
    for (float& v : vp.mean_lpcc) v *= inv_w;

    median_iqr_inplace(log_f0s.data(), log_f0s.size(), vp.median_log_f0, vp.iqr_log_f0);
    vp.median_f0_hz = 150.0f * std::pow(2.0f, vp.median_log_f0);

    const float mean_clarity = clarity_sum / static_cast<float>(voiced.size());
    const float iqr_st = 12.0f * vp.iqr_log_f0;
    const float len_factor = std::min(1.0f, static_cast<float>(voiced.size()) / 24.0f);
    const float pitch_cons = std::clamp(1.0f - std::max(0.0f, iqr_st - 5.0f) / 8.0f, 0.0f, 1.0f);
    const float conf = std::clamp(0.45f * mean_clarity + 0.30f * len_factor + 0.25f * pitch_cons,
                                  0.0f, 0.99f);
    if (mean_clarity < 0.64f || iqr_st > 9.5f || conf < kMinEnrollConfidence) {
        ++impl_->stats.enroll_failed;
        return res;
    }

    vp.valid = true;
    vp.voiced_frames = static_cast<int>(voiced.size());
    vp.confidence = conf;
    impl_->voiceprint = vp;
    ++impl_->stats.enroll_ok;
    impl_->stats.last_confidence = conf;

    res.ok = true;
    res.voiced_frames = vp.voiced_frames;
    res.confidence = conf;
    res.pitch_hz = vp.median_f0_hz;
    return res;
}

CallerEnrollResult CallerVoice::enroll(const PcmRingView& ring, uint64_t detected_end_sample,
                                       float noise_rms) {
    std::vector<int16_t> slice;
    const size_t win = static_cast<size_t>(impl_->cfg.enroll_window_ms) * 16U;
    if (!extract_ring_slice(ring, detected_end_sample, win, slice)) {
        impl_->voiceprint.wipe();
        impl_->reset_segment_state();
        ++impl_->stats.enroll_failed;
        return CallerEnrollResult{};
    }
    return enroll(slice.data(), slice.size(), noise_rms);
}

CallerMatchResult CallerVoice::matches(const int16_t* samples, size_t count, float noise_rms, bool same_keyword) {
    CallerMatchResult res{};
    res.has_enrollment = impl_->voiceprint.valid;
    if (!impl_->voiceprint.valid) {
        ++impl_->stats.repeat_matches_rejected;
        return res;
    }

    const auto& tbl = dsp_tables();
    const auto voiced = extract_slice_voiced(samples, count, noise_rms, tbl);
    res.voiced_frames = static_cast<int>(voiced.size());
    if (res.voiced_frames < kMinMatchVoicedFrames) {
        ++impl_->stats.repeat_matches_rejected;
        impl_->stats.last_similarity = 0.0f;
        impl_->stats.last_confidence = 0.0f;
        return res;
    }

    const auto [sim, conf] = score_voiced_indexed(
        voiced.size(),
        [&](size_t i) -> const VoicedFrame& { return voiced[i]; },
        impl_->voiceprint, tbl);
    res.similarity = sim;
    res.confidence = conf;
    res.matched = conf >= kMinDecisionConfidence && sim >= (same_keyword ? kRepeatNameThreshold : kMatchThreshold);
    impl_->stats.last_similarity = sim;
    impl_->stats.last_confidence = conf;
    if (res.matched) ++impl_->stats.repeat_matches_accepted;
    else ++impl_->stats.repeat_matches_rejected;
    return res;
}

CallerMatchResult CallerVoice::matches(const PcmRingView& ring, uint64_t detected_end_sample,
                                       float noise_rms) {
    std::vector<int16_t> slice;
    const size_t win = static_cast<size_t>(impl_->cfg.enroll_window_ms) * 16U;
    if (!extract_ring_slice(ring, detected_end_sample, win, slice)) {
        CallerMatchResult res{};
        res.has_enrollment = impl_->voiceprint.valid;
        ++impl_->stats.repeat_matches_rejected;
        return res;
    }
    return matches(slice.data(), slice.size(), noise_rms);
}

CallerFeedResult CallerVoice::feed(const int16_t* samples, size_t count, float noise_rms,
                                   std::vector<int16_t>& out_pcm) {
    out_pcm.clear();
    CallerFeedResult res{};
    if (!impl_->voiceprint.valid) {
        res.decision = CallerFeedDecision::NoEnrollment;
        if (samples && count > 0) ++impl_->stats.frames_no_enrollment;
        return res;
    }
    if (!samples || count == 0) {
        res.decision = CallerFeedDecision::Silence;
        return res;
    }

    bool any_step = false, any_accepted = false, any_pending = false, any_rejected = false;
    bool any_voice = false, switched = false, got_score = false;
    CallerFeedDecision last_dec = CallerFeedDecision::Silence;
    float last_sim = impl_->stats.last_similarity;
    float last_conf = impl_->stats.last_confidence;

    auto apply_step = [&](const int16_t* hop) {
        const auto step = impl_->process_hop(hop, noise_rms, out_pcm);
        any_step = true;
        last_dec = step.decision;
        if (step.decision == CallerFeedDecision::Accepted) any_accepted = true;
        if (step.decision == CallerFeedDecision::Pending) any_pending = true;
        if (step.decision == CallerFeedDecision::Rejected) any_rejected = true;
        if (step.voice_activity) any_voice = true;
        if (step.switched) switched = true;
        if (step.scored) { last_sim = step.similarity; last_conf = step.confidence; got_score = true; }
    };

    size_t pos = 0;
    if (impl_->rem_count > 0) {
        const size_t need = kHopSamples - impl_->rem_count;
        const size_t take = std::min(need, count);
        std::memcpy(impl_->rem_buf.data() + impl_->rem_count, samples, take * sizeof(int16_t));
        impl_->rem_count += take;
        pos += take;
        if (impl_->rem_count == kHopSamples) {
            apply_step(impl_->rem_buf.data());
            impl_->rem_count = 0;
        }
    }
    while (pos + kHopSamples <= count) {
        apply_step(samples + pos);
        pos += kHopSamples;
    }
    if (pos < count) {
        impl_->rem_count = count - pos;
        std::memcpy(impl_->rem_buf.data(), samples + pos, impl_->rem_count * sizeof(int16_t));
    }

    if (!any_step) {
        if (impl_->seg_state == Impl::SegState::Collecting) res.decision = CallerFeedDecision::Pending;
        else if (impl_->seg_state == Impl::SegState::Accepted) {
            res.decision = (impl_->foreign_ms > 0) ? CallerFeedDecision::Pending : CallerFeedDecision::Accepted;
        } else if (impl_->seg_state == Impl::SegState::Rejected) res.decision = CallerFeedDecision::Rejected;
        else res.decision = CallerFeedDecision::Silence;
    } else if (switched || last_dec == CallerFeedDecision::Rejected) {
        res.decision = CallerFeedDecision::Rejected;
    } else if (last_dec == CallerFeedDecision::Accepted || (any_accepted && !any_rejected && !any_pending)) {
        res.decision = CallerFeedDecision::Accepted;
        res.voice_activity = any_voice;
    } else if (last_dec == CallerFeedDecision::Pending || any_pending) {
        res.decision = CallerFeedDecision::Pending;
    } else {
        res.decision = CallerFeedDecision::Silence;
    }

    res.switched_mid_segment = switched;
    if (got_score) {
        res.similarity = last_sim;
        res.confidence = last_conf;
        impl_->stats.last_similarity = last_sim;
        impl_->stats.last_confidence = last_conf;
    }

    switch (res.decision) {
        case CallerFeedDecision::Accepted:     ++impl_->stats.frames_accepted; break;
        case CallerFeedDecision::Rejected:     ++impl_->stats.frames_rejected; break;
        case CallerFeedDecision::Pending:      ++impl_->stats.frames_pending; break;
        case CallerFeedDecision::Silence:      ++impl_->stats.frames_silence; break;
        case CallerFeedDecision::NoEnrollment: ++impl_->stats.frames_no_enrollment; break;
    }
    return res;
}

bool CallerVoice::locked() const { return impl_->voiceprint.valid; }
void CallerVoice::reset_segment() { impl_->reset_segment_state(); }
void CallerVoice::reset() { impl_->voiceprint.wipe(); impl_->reset_segment_state(); }
void CallerVoice::clear() { reset(); }
void CallerVoice::reset_stats() { impl_->stats = CallerVoiceStats{}; }
CallerVoiceStats CallerVoice::stats() const { return impl_->stats; }

} // namespace openstation
