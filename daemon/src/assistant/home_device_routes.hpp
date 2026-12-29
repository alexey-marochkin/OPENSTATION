#pragma once

#include "assistant/assistant_catalog.hpp"
#include "config.hpp"
#include "net/ha_client.hpp"
#include "net/yandex_iot.hpp"
#include "utils/json_min.hpp"
#include "utils/text.hpp"

#include <mbedtls/sha256.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace openstation::home_routes {

// Максимальное число записей долговременной памяти привязок устройств к сервису.
constexpr size_t kMaxStoredRoutes = 32;
// Максимальная длина отображаемого названия или комнаты в UTF-8 байтах.
constexpr size_t kMaxLabelBytes = 80;
// Максимальное число устройств, возвращаемых при кросс-поиске в одном сервисе.
constexpr size_t kMaxCrossSearchItems = 25;

// Результат проверки ответа Яндекс Умного дома на предмет action_result.
struct YandexActionVerdict {
    bool confirmed_done = false;
    bool explicit_error = false;
    bool not_found_or_denied = false;
    std::string error_code;
    std::string error_message;
};

// Краткие метаданные наблюдаемой цели (устройства или сценария) в оперативном кэше.
struct ObservedHomeTarget {
    std::string kind; // "device" | "scenario"
    std::string name;
    std::string room;
};

// Запись проверенной привязки человекочитаемого названия/комнаты к сервису без секретов и сырых ID.
struct HomeDeviceRoute {
    std::string service;      // "ha" | "yandex"
    std::string kind;         // "device" | "scenario"
    std::string name;         // очищенное название без ID и секретов
    std::string room;         // очищенная комната (может быть пустой)
    std::string account_hash; // необратимый SHA-256 отпечаток аккаунта/сервера
    std::string target_hash;  // необратимый SHA-256 отпечаток entity_id/device_id/scenario_id
    int64_t updated_at = 0;   // время последнего подтверждённого успеха (Unix сек)
    int hits = 1;
};

namespace detail {

// Вычисляет необратимый 128-битный SHA-256 отпечаток (32 hex-символа) через mbedtls с разделителем домена.
inline std::string hash_hex_128(const std::string& domain_tag, const std::string& payload) {
    std::string input;
    input.reserve(domain_tag.size() + 1 + payload.size());
    input.append(domain_tag);
    input.push_back('\0');
    input.append(payload);

    unsigned char digest[32] = {};
    if (mbedtls_sha256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest, 0) != 0) {
        return {};
    }
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (int i = 0; i < 16; ++i) {
        out.push_back(kHex[(digest[i] >> 4) & 0x0F]);
        out.push_back(kHex[digest[i] & 0x0F]);
    }
    return out;
}

// Проверяет, состоит ли строка из 32 строчных hex-символов (валидный отпечаток).
inline bool is_valid_hash_128(const std::string& s) {
    if (s.size() != 32) return false;
    for (char c : s) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!hex) return false;
    }
    return true;
}

// Проверяет, похожа ли строка на сырой технический идентификатор (entity_id, UUID, длинный hex).
inline bool looks_like_raw_id(const std::string& s) {
    if (s.empty()) return false;
    bool has_space = false;
    bool has_dot = false;
    bool has_non_ascii = false;
    bool all_id_chars = true;
    bool all_hex_dash = true;
    size_t hex_digits = 0;
    for (unsigned char c : s) {
        if (c == ' ') has_space = true;
        if (c == '.') has_dot = true;
        if (c >= 0x80) has_non_ascii = true;
        const bool is_id = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        if (!is_id) all_id_chars = false;
        const bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (is_hex) ++hex_digits;
        if (!is_hex && c != '-') all_hex_dash = false;
    }
    if (has_space || has_non_ascii) return false;
    if (all_id_chars && has_dot) {
        const size_t dot = s.find('.');
        if (dot > 0 && dot + 1 < s.size()) return true;
    }
    if (all_hex_dash && hex_digits >= 16) return true;
    if (all_id_chars && s.size() >= 24 && s.find('_') == std::string::npos && s.find('-') != std::string::npos) {
        return true;
    }
    return false;
}

// Проверяет, содержит ли строка признаки секрета, токена или сетевого адреса.
inline bool looks_like_secret_or_url(const std::string& lower_s) {
    static const char* const kBlocked[] = {
        "http://", "https://", "://", "bearer ", "token", "password", "secret",
        "api_key", "apikey", "y0_", "eyj", "sk-", "aiza", "ghp_", "oauth"
    };
    for (const char* pat : kBlocked) {
        if (lower_s.find(pat) != std::string::npos) return true;
    }
    return false;
}

// Подсчитывает количество UTF-8 символов (кодовых точек) в валидной строке.
inline size_t utf8_char_count(const std::string& s) {
    size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++count;
    }
    return count;
}

// Срезает один или два символа русского падежного окончания у длинных слов (>= 5 символов) для мягкого поиска.
inline std::string soft_ru_stem(const std::string& word) {
    if (utf8_char_count(word) < 5) return word;
    static const char* const kTwoCharEndings[] = {
        "ая", "яя", "ое", "ее", "ой", "ей", "ом", "ем", "ую", "юю", "ах", "ях", "ам", "ям", "ов", "ев", "ий", "ый"
    };
    for (const char* suf : kTwoCharEndings) {
        const size_t slen = std::strlen(suf);
        if (word.size() > slen && word.compare(word.size() - slen, slen, suf) == 0) {
            const std::string stemmed = word.substr(0, word.size() - slen);
            if (utf8_char_count(stemmed) >= 4) return stemmed;
        }
    }
    static const char* const kOneCharEndings[] = {
        "а", "я", "е", "и", "у", "ю", "ы", "о", "ь"
    };
    for (const char* suf : kOneCharEndings) {
        const size_t slen = std::strlen(suf);
        if (word.size() > slen && word.compare(word.size() - slen, slen, suf) == 0) {
            const std::string stemmed = word.substr(0, word.size() - slen);
            if (utf8_char_count(stemmed) >= 4) return stemmed;
        }
    }
    return word;
}

// Разбивает нормализованный ключ на токены, опционально отбрасывая служебные русские предлоги.
inline std::vector<std::string> split_tokens(const std::string& norm, bool drop_stop_words) {
    std::vector<std::string> raw;
    size_t i = 0;
    while (i < norm.size()) {
        while (i < norm.size() && norm[i] == ' ') ++i;
        size_t j = i;
        while (j < norm.size() && norm[j] != ' ') ++j;
        if (j > i) raw.push_back(norm.substr(i, j - i));
        i = j;
    }
    if (!drop_stop_words || raw.size() <= 1) return raw;
    std::vector<std::string> filtered;
    for (const auto& w : raw) {
        if (w == "в" || w == "во" || w == "на" || w == "у" || w == "из" || w == "по" || w == "с" || w == "к" || w == "для") {
            continue;
        }
        filtered.push_back(w);
    }
    return filtered.empty() ? raw : filtered;
}

// Возвращает читаемую русскую подсказку категории для типов устройств Яндекса (для поиска по запросу).
inline std::string yandex_type_keywords(const std::string& dtype) {
    const std::string low = ascii_and_ru_lower(dtype);
    std::string kw;
    if (low.find("light") != std::string::npos) kw += " свет лампа светильник люстра";
    if (low.find("socket") != std::string::npos) kw += " розетка";
    if (low.find("switch") != std::string::npos) kw += " выключатель реле";
    if (low.find("vacuum") != std::string::npos) kw += " пылесос";
    if (low.find("thermostat") != std::string::npos || low.find("ac") != std::string::npos) kw += " климат кондиционер термостат";
    if (low.find("humidifier") != std::string::npos) kw += " увлажнитель";
    if (low.find("purifier") != std::string::npos) kw += " очиститель";
    if (low.find("kettle") != std::string::npos) kw += " чайник";
    if (low.find("curtain") != std::string::npos || low.find("openable") != std::string::npos) kw += " шторы жалюзи";
    if (low.find("media_device.tv") != std::string::npos) kw += " телевизор тв";
    if (low.find("sensor") != std::string::npos) kw += " датчик сенсор";
    return kw;
}

// Возвращает читаемую русскую подсказку категории для доменов Home Assistant (для поиска по запросу).
inline std::string ha_domain_keywords(const std::string& domain, const std::string& device_class) {
    std::string kw = domain + " " + device_class;
    if (domain == "light") kw += " свет лампа светильник люстра";
    else if (domain == "switch") kw += " выключатель розетка реле";
    else if (domain == "climate") kw += " климат кондиционер термостат";
    else if (domain == "cover") kw += " шторы жалюзи";
    else if (domain == "vacuum") kw += " пылесос";
    else if (domain == "humidifier") kw += " увлажнитель";
    else if (domain == "fan") kw += " вентилятор";
    else if (domain == "scene" || domain == "script") kw += " сценарий сцена";
    else if (domain == "sensor" || domain == "binary_sensor") kw += " датчик сенсор";
    return kw;
}

} // namespace detail

// Очищает название устройства или комнаты от управляющих символов, секретов, URL и сырых ID.
inline std::string sanitize_label(const std::string& raw, size_t max_bytes = kMaxLabelBytes) {
    std::string clean = utf8_sanitize(raw);
    std::string out;
    out.reserve(std::min(clean.size(), max_bytes));
    bool prev_space = true;
    for (size_t i = 0; i < clean.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(clean[i]);
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        if (c < 0x20 || c == 0x7F) continue;
        out.push_back(static_cast<char>(c));
        prev_space = false;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    out = utf8_prefix(out, max_bytes);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.empty()) return {};
    const std::string low = ascii_and_ru_lower(out);
    if (detail::looks_like_secret_or_url(low)) return {};
    if (detail::looks_like_raw_id(out)) return {};
    return out;
}

// Нормализует название/комнату/запрос для регистронезависимого сравнения (UTF-8, ё->е, без пунктуации).
inline std::string normalize_match_key(const std::string& raw) {
    const std::string low = ascii_and_ru_lower(utf8_sanitize(raw));
    std::string out;
    out.reserve(low.size());
    bool prev_space = true;
    for (size_t i = 0; i < low.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(low[i]);
        if (c < 0x80) {
            if (std::isalnum(c)) {
                out.push_back(static_cast<char>(c));
                prev_space = false;
            } else if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            if (c == 0xC2 && i + 1 < low.size() &&
                (static_cast<unsigned char>(low[i + 1]) == 0xAB || static_cast<unsigned char>(low[i + 1]) == 0xBB)) {
                if (!prev_space) {
                    out.push_back(' ');
                    prev_space = true;
                }
                ++i;
                continue;
            }
            out.push_back(static_cast<char>(c));
            prev_space = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Оценивает совпадение кандидата (название, комната, доп. контекст) с запросом (0 — нет, 1 — слова/подстрока, 2 — точное).
inline int match_query_score(const std::string& query,
                             const std::string& name,
                             const std::string& room,
                             const std::string& extra = "") {
    const std::string nq = normalize_match_key(query);
    if (nq.empty()) return 1;
    const std::string nn = normalize_match_key(name);
    const std::string nr = normalize_match_key(room);
    if (nn.empty() && nr.empty() && extra.empty()) return 0;

    if (!nn.empty() && nn == nq) return 2;
    const std::string name_room = (!nn.empty() && !nr.empty()) ? (nn + " " + nr) : (nn + nr);
    const std::string room_name = (!nn.empty() && !nr.empty()) ? (nr + " " + nn) : name_room;
    if (!name_room.empty() && (name_room == nq || room_name == nq)) return 2;

    const std::string combined = normalize_match_key(name + " " + room + " " + extra);
    if (combined.find(nq) != std::string::npos) return 1;

    const auto q_tokens = detail::split_tokens(nq, /*drop_stop_words=*/true);
    if (q_tokens.empty()) return 0;
    const auto c_tokens = detail::split_tokens(combined, /*drop_stop_words=*/false);
    for (const auto& qt : q_tokens) {
        const std::string qstem = detail::soft_ru_stem(qt);
        bool token_hit = false;
        for (const auto& ct : c_tokens) {
            if (ct == qt || ct.find(qt) != std::string::npos) {
                token_hit = true;
                break;
            }
            if (qstem.size() >= 4 && ct.rfind(qstem, 0) == 0) {
                token_hit = true;
                break;
            }
        }
        if (!token_hit) return 0;
    }
    return 1;
}

// Возвращает необратимый отпечаток настроенного сервера/токена Home Assistant или пустую строку.
inline std::string ha_account_fingerprint(const HomeAssistantConfig& cfg) {
    if (!ha_is_configured(cfg)) return {};
    return detail::hash_hex_128("ha-account-v1", ha_normalized_base_url(cfg.url) + '\0' + cfg.token);
}

// Возвращает необратимый отпечаток активного OAuth-токена Яндекс Умного дома или пустую строку.
inline std::string yandex_account_fingerprint(const YandexIotConfig& cfg) {
    if (!yandex_iot_is_configured(cfg)) return {};
    return detail::hash_hex_128("yandex-account-v1", cfg.token);
}

// Возвращает необратимый отпечаток идентификатора устройства/сценария для сверки владения и запретов без раскрытия ID.
inline std::string target_fingerprint(const std::string& service,
                                      const std::string& kind,
                                      const std::string& raw_id) {
    if (service.empty() || kind.empty() || raw_id.empty()) return {};
    return detail::hash_hex_128("home-target-v1", service + '\0' + kind + '\0' + raw_id);
}

// Проверяет ответ yandex_iot_control на наличие явного action_result.status == "DONE" и отсутствие ошибок API.
inline YandexActionVerdict verify_yandex_action_result(const json::Value& control_body,
                                                       const std::string& device_id,
                                                       const std::string& capability_type = "",
                                                       const std::string& instance = "") {
    YandexActionVerdict verdict;
    if (!control_body.is_obj()) {
        verdict.explicit_error = true;
        verdict.error_message = "Пустой ответ Яндекс Умного дома";
        return verdict;
    }
    const auto* ok_v = control_body.get("ok");
    if (!ok_v || !ok_v->is_bool() || !ok_v->as_bool(false)) {
        verdict.explicit_error = true;
        if (const auto* err = control_body.get("error"); err && err->is_str()) {
            verdict.error_message = err->as_str();
            if (verdict.error_message.find("отключено") != std::string::npos ||
                verdict.error_message.find("DEVICE_NOT_FOUND") != std::string::npos) {
                verdict.not_found_or_denied = true;
            }
        }
        return verdict;
    }

    const auto* resp = control_body.get("response");
    if (!resp || !resp->is_obj()) {
        // HTTP 200 без разобранного тела ответа: не считаем ошибкой транспорта, но не закрепляем привязку.
        return verdict;
    }
    if (const auto* st = resp->get("status"); st && st->is_str() && st->as_str() != "ok") {
        verdict.explicit_error = true;
        verdict.error_code = st->as_str();
        if (const auto* msg = resp->get("message"); msg && msg->is_str()) verdict.error_message = msg->as_str();
        if (verdict.error_message.empty()) verdict.error_message = "Яндекс Умный дом вернул статус: " + verdict.error_code;
        if (verdict.error_code == "DEVICE_NOT_FOUND") verdict.not_found_or_denied = true;
        return verdict;
    }

    const auto* devices = resp->get("devices");
    if (!devices || !devices->is_arr() || devices->arr_val.empty()) {
        return verdict;
    }

    const json::Value* matched_dev = nullptr;
    for (const auto& d : devices->arr_val) {
        if (!d.is_obj()) continue;
        const auto* id = d.get("id");
        if (id && id->is_str() && id->as_str() == device_id) {
            matched_dev = &d;
            break;
        }
    }
    if (!matched_dev) {
        verdict.explicit_error = true;
        verdict.error_code = "DEVICE_MISSING_IN_RESPONSE";
        verdict.error_message = "Яндекс Умный дом не подтвердил выполнение команды для устройства";
        return verdict;
    }

    auto read_ar = [&](const json::Value& ar, bool& saw_done) -> bool {
        if (!ar.is_obj()) return true;
        const auto* st = ar.get("status");
        const std::string status = (st && st->is_str()) ? st->as_str() : "";
        if (status == "DONE") {
            saw_done = true;
            return true;
        }
        verdict.explicit_error = true;
        if (const auto* ec = ar.get("error_code"); ec && ec->is_str()) verdict.error_code = ec->as_str();
        if (const auto* em = ar.get("error_message"); em && em->is_str()) verdict.error_message = em->as_str();
        if (verdict.error_code.empty()) verdict.error_code = status.empty() ? "ACTION_FAILED" : status;
        if (verdict.error_message.empty()) {
            verdict.error_message = "Команда Яндекс Умного дома не выполнена (" + verdict.error_code + ")";
        }
        if (verdict.error_code == "DEVICE_NOT_FOUND" || verdict.error_code == "FORBIDDEN") {
            verdict.not_found_or_denied = true;
        }
        return false;
    };

    bool saw_done = false;
    if (const auto* dev_ar = matched_dev->get("action_result"); dev_ar && dev_ar->is_obj()) {
        if (!read_ar(*dev_ar, saw_done)) return verdict;
    }

    if (const auto* caps = matched_dev->get("capabilities"); caps && caps->is_arr()) {
        for (const auto& cap : caps->arr_val) {
            if (!cap.is_obj()) continue;
            const auto* ctype = cap.get("type");
            const bool type_ok = capability_type.empty() || !ctype || !ctype->is_str() || ctype->as_str() == capability_type;
            if (const auto* cap_ar = cap.get("action_result"); cap_ar && cap_ar->is_obj()) {
                bool local_done = false;
                if (!read_ar(*cap_ar, local_done)) return verdict;
                if (local_done && type_ok) saw_done = true;
            }
            if (const auto* state = cap.get("state"); state && state->is_obj()) {
                const auto* inst = state->get("instance");
                const bool inst_ok = instance.empty() || !inst || !inst->is_str() || inst->as_str() == instance;
                if (const auto* ar = state->get("action_result"); ar && ar->is_obj()) {
                    bool local_done = false;
                    if (!read_ar(*ar, local_done)) return verdict;
                    if (local_done && type_ok && inst_ok) saw_done = true;
                }
            }
        }
    }
    if (saw_done && !verdict.explicit_error) {
        verdict.confirmed_done = true;
    }
    return verdict;
}

// Оперативный кэш наблюдаемых устройств и сценариев, привязанный к отпечаткам текущих аккаунтов (без кэширования токенов).
class ObservedHomeCatalog {
public:
    // Обновляет кэш сущностей Home Assistant для указанного отпечатка аккаунта (full_snapshot заменяет снимок целиком).
    void update_ha(const std::string& account_hash, const json::Value& entities, bool full_snapshot) {
        std::lock_guard<std::mutex> lk(mu_);
        if (account_hash.empty()) {
            ha_account_hash_.clear();
            ha_targets_.clear();
            return;
        }
        if (ha_account_hash_ != account_hash || full_snapshot) {
            ha_account_hash_ = account_hash;
            ha_targets_.clear();
        }
        if (!entities.is_arr()) return;
        for (const auto& e : entities.arr_val) {
            if (!e.is_obj()) continue;
            const auto* eid = e.get("entity_id");
            if (!eid || !eid->is_str() || eid->as_str().empty()) continue;
            const auto* dom = e.get("domain");
            const std::string domain = (dom && dom->is_str()) ? dom->as_str() : "";
            const std::string kind = (domain == "scene" || domain == "script") ? "scenario" : "device";
            const std::string raw_name = (e.get("name") && e.get("name")->is_str()) ? e.get("name")->as_str() : "";
            const std::string raw_area = (e.get("area") && e.get("area")->is_str()) ? e.get("area")->as_str() : "";
            const std::string name = sanitize_label(raw_name);
            if (name.empty()) continue;
            ha_targets_[eid->as_str()] = ObservedHomeTarget{kind, name, sanitize_label(raw_area)};
        }
    }

    // Обновляет кэш устройств и сценариев Яндекса с проверкой allows_device (скрытые устройства не попадают в кэш).
    void update_yandex(const std::string& account_hash,
                       const YandexIotConfig& cfg,
                       const json::Value& info_body,
                       bool full_snapshot) {
        std::lock_guard<std::mutex> lk(mu_);
        if (account_hash.empty() || !yandex_iot_is_configured(cfg)) {
            yandex_account_hash_.clear();
            yandex_targets_.clear();
            return;
        }
        if (yandex_account_hash_ != account_hash || full_snapshot) {
            yandex_account_hash_ = account_hash;
            yandex_targets_.clear();
        }
        if (!info_body.is_obj()) return;
        if (const auto* devs = info_body.get("devices"); devs && devs->is_arr()) {
            for (const auto& d : devs->arr_val) {
                if (!d.is_obj()) continue;
                const auto* did = d.get("id");
                if (!did || !did->is_str() || !cfg.allows_device(did->as_str())) continue;
                const std::string raw_name = (d.get("name") && d.get("name")->is_str()) ? d.get("name")->as_str() : "";
                const std::string raw_room = (d.get("room") && d.get("room")->is_str()) ? d.get("room")->as_str() : "";
                const std::string name = sanitize_label(raw_name);
                if (name.empty()) continue;
                yandex_targets_["device:" + did->as_str()] = ObservedHomeTarget{"device", name, sanitize_label(raw_room)};
            }
        }
        if (const auto* scens = info_body.get("scenarios"); scens && scens->is_arr()) {
            for (const auto& s : scens->arr_val) {
                if (!s.is_obj()) continue;
                const auto* sid = s.get("id");
                if (!sid || !sid->is_str() || !YandexIotConfig::valid_id(sid->as_str())) continue;
                const std::string raw_name = (s.get("name") && s.get("name")->is_str()) ? s.get("name")->as_str() : "";
                const std::string name = sanitize_label(raw_name);
                if (name.empty()) continue;
                yandex_targets_["scenario:" + sid->as_str()] = ObservedHomeTarget{"scenario", name, ""};
            }
        }
    }

    // Ищет наблюдаемую сущность Home Assistant при совпадении текущего отпечатка аккаунта.
    bool lookup_ha(const std::string& account_hash, const std::string& entity_id, ObservedHomeTarget& out) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (account_hash.empty() || account_hash != ha_account_hash_) return false;
        auto it = ha_targets_.find(entity_id);
        if (it == ha_targets_.end()) return false;
        out = it->second;
        return true;
    }

    // Ищет наблюдаемую цель Яндекса при совпадении отпечатка аккаунта и действующем разрешении allows_device.
    bool lookup_yandex(const std::string& account_hash,
                       const YandexIotConfig& cfg,
                       const std::string& kind,
                       const std::string& raw_id,
                       ObservedHomeTarget& out) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (account_hash.empty() || account_hash != yandex_account_hash_) return false;
        if (kind == "device" && !cfg.allows_device(raw_id)) return false;
        auto it = yandex_targets_.find(kind + ":" + raw_id);
        if (it == yandex_targets_.end()) return false;
        out = it->second;
        return true;
    }

    // Удаляет конкретное устройство Яндекса из оперативного кэша (например, при скрытии).
    void forget_yandex_device(const std::string& device_id) {
        std::lock_guard<std::mutex> lk(mu_);
        yandex_targets_.erase("device:" + device_id);
    }

    // Очищает оперативный кэш Home Assistant.
    void clear_ha() {
        std::lock_guard<std::mutex> lk(mu_);
        ha_account_hash_.clear();
        ha_targets_.clear();
    }

    // Очищает оперативный кэш Яндекс Умного дома.
    void clear_yandex() {
        std::lock_guard<std::mutex> lk(mu_);
        yandex_account_hash_.clear();
        yandex_targets_.clear();
    }

    // Полностью очищает оперативный кэш обоих сервисов.
    void clear_all() {
        std::lock_guard<std::mutex> lk(mu_);
        ha_account_hash_.clear();
        ha_targets_.clear();
        yandex_account_hash_.clear();
        yandex_targets_.clear();
    }

private:
    mutable std::mutex mu_;
    std::string ha_account_hash_;
    std::map<std::string, ObservedHomeTarget> ha_targets_;
    std::string yandex_account_hash_;
    std::map<std::string, ObservedHomeTarget> yandex_targets_;
};

// Локальное хранилище проверенных привязок устройств и комнат к сервисам умного дома вне config.json.
class HomeDeviceRouteStore {
public:
    // Загружает проверенные привязки из локального файла без сетевых обращений.
    bool load(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu_);
        routes_.clear();
        if (path.empty()) return false;
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs) return false;
        const auto size = ifs.tellg();
        if (size <= 0 || size > 64 * 1024) return false;
        std::string content(static_cast<size_t>(size), '\0');
        if (!ifs.seekg(0) || !ifs.read(content.data(), size)) return false;

        json::Value root;
        if (!json::Parser::parse(content, root) || !root.is_obj()) return false;
        const auto* arr = root.get("routes");
        if (!arr || !arr->is_arr()) return false;

        for (const auto& item : arr->arr_val) {
            if (!item.is_obj()) continue;
            HomeDeviceRoute r;
            const auto str_of = [&](const char* key) {
                const auto* v = item.get(key);
                return (v && v->is_str()) ? v->as_str() : std::string();
            };
            r.service = str_of("service");
            r.kind = str_of("kind");
            r.name = sanitize_label(str_of("name"));
            r.room = sanitize_label(str_of("room"));
            r.account_hash = str_of("accountHash");
            r.target_hash = str_of("targetHash");
            r.updated_at = item.get("updatedAt") ? item.get("updatedAt")->as_int(0) : 0;
            r.hits = std::max(1, static_cast<int>(item.get("hits") ? item.get("hits")->as_int(1) : 1));
            if ((r.service != "ha" && r.service != "yandex") ||
                (r.kind != "device" && r.kind != "scenario") ||
                r.name.empty() ||
                !detail::is_valid_hash_128(r.account_hash) ||
                !detail::is_valid_hash_128(r.target_hash)) {
                continue;
            }
            routes_.push_back(std::move(r));
            if (routes_.size() >= kMaxStoredRoutes) break;
        }
        return true;
    }

    // Атомарно сохраняет привязки в отдельный файл с правами 0600 без секретов и сырых ID.
    bool save(const std::string& path) const {
        if (path.empty()) return false;
        json::Value root = json::Value::make_obj();
        root["version"] = json::Value::make_int(1);
        json::Value arr = json::Value::make_arr();
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& r : routes_) {
                json::Value item = json::Value::make_obj();
                item["service"] = json::Value::make_str(r.service);
                item["kind"] = json::Value::make_str(r.kind);
                item["name"] = json::Value::make_str(r.name);
                if (!r.room.empty()) item["room"] = json::Value::make_str(r.room);
                item["accountHash"] = json::Value::make_str(r.account_hash);
                item["targetHash"] = json::Value::make_str(r.target_hash);
                item["updatedAt"] = json::Value::make_int(r.updated_at);
                item["hits"] = json::Value::make_int(r.hits);
                arr.push(std::move(item));
            }
        }
        root["routes"] = std::move(arr);

        const auto slash = path.find_last_of('/');
        if (slash != std::string::npos) {
            const std::string dir = path.substr(0, slash);
            if (!dir.empty()) ::mkdir(dir.c_str(), 0755);
        }
        const std::string tmp = path + ".tmp";
        int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return false;
        if (::fchmod(fd, 0600) != 0) {
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        FILE* fp = ::fdopen(fd, "wb");
        if (!fp) {
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        const std::string body = root.dump(2) + "\n";
        const size_t written = std::fwrite(body.data(), 1, body.size(), fp);
        bool ok = (written == body.size());
        if (std::fflush(fp) != 0) ok = false;
        if (::fsync(fileno(fp)) != 0) ok = false;
        if (std::fclose(fp) != 0) ok = false;
        if (!ok) {
            ::unlink(tmp.c_str());
            return false;
        }
        if (std::rename(tmp.c_str(), path.c_str()) != 0) {
            ::unlink(tmp.c_str());
            return false;
        }
        return true;
    }

    // Закрепляет привязку после подтверждённого успешного управления и вытесняет самую старую при переполнении.
    bool record_verified_success(const std::string& service,
                                 const std::string& kind,
                                 const std::string& raw_name,
                                 const std::string& raw_room,
                                 const std::string& account_hash,
                                 const std::string& target_hash,
                                 int64_t now_sec = 0) {
        if (service != "ha" && service != "yandex") return false;
        if (kind != "device" && kind != "scenario") return false;
        if (!detail::is_valid_hash_128(account_hash) || !detail::is_valid_hash_128(target_hash)) return false;

        const std::string name = sanitize_label(raw_name);
        const std::string room = sanitize_label(raw_room);
        if (name.empty()) return false;
        const int64_t ts = now_sec > 0 ? now_sec : static_cast<int64_t>(std::time(nullptr));

        std::lock_guard<std::mutex> lk(mu_);
        const std::string norm_n = normalize_match_key(name);
        const std::string norm_r = normalize_match_key(room);
        for (auto& r : routes_) {
            const bool same_target = (r.service == service && r.account_hash == account_hash && r.target_hash == target_hash);
            const bool same_label = (r.service == service && r.kind == kind && r.account_hash == account_hash &&
                                     normalize_match_key(r.name) == norm_n && normalize_match_key(r.room) == norm_r);
            if (same_target || same_label) {
                r.kind = kind;
                r.name = name;
                r.room = room;
                r.target_hash = target_hash;
                r.updated_at = ts;
                if (r.hits < 1000000) ++r.hits;
                return true;
            }
        }
        if (routes_.size() >= kMaxStoredRoutes) {
            auto oldest = std::min_element(routes_.begin(), routes_.end(), [](const HomeDeviceRoute& a, const HomeDeviceRoute& b) {
                return a.updated_at < b.updated_at;
            });
            if (oldest != routes_.end()) routes_.erase(oldest);
        }
        HomeDeviceRoute entry;
        entry.service = service;
        entry.kind = kind;
        entry.name = name;
        entry.room = room;
        entry.account_hash = account_hash;
        entry.target_hash = target_hash;
        entry.updated_at = ts;
        entry.hits = 1;
        routes_.push_back(std::move(entry));
        return true;
    }

    // Удаляет привязку конкретной цели (например, при DEVICE_NOT_FOUND или скрытии устройства).
    bool forget_target(const std::string& service, const std::string& target_hash) {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t before = routes_.size();
        routes_.erase(std::remove_if(routes_.begin(), routes_.end(), [&](const HomeDeviceRoute& r) {
            return r.service == service && r.target_hash == target_hash;
        }), routes_.end());
        return routes_.size() != before;
    }

    // Удаляет все привязки указанного сервиса ("ha" или "yandex").
    bool clear_service(const std::string& service) {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t before = routes_.size();
        routes_.erase(std::remove_if(routes_.begin(), routes_.end(), [&](const HomeDeviceRoute& r) {
            return r.service == service;
        }), routes_.end());
        return routes_.size() != before;
    }

    // Полностью очищает локальную память привязок.
    bool clear_all() {
        std::lock_guard<std::mutex> lk(mu_);
        const bool had = !routes_.empty();
        routes_.clear();
        return had;
    }

    // Вычищает привязки сменившихся/отключённых аккаунтов и скрытых устройств Яндекса по текущему конфигу.
    bool sync_with_config(const HomeAssistantConfig& ha, const YandexIotConfig& yiot) {
        const std::string ha_fp = ha_account_fingerprint(ha);
        const std::string yiot_token_fp = yiot.token.empty()
            ? std::string()
            : detail::hash_hex_128("yandex-account-v1", yiot.token);

        std::set<std::string> blocked_yandex;
        for (const auto& id : yiot.disabled_device_ids) {
            blocked_yandex.insert(target_fingerprint("yandex", "device", id));
        }

        std::lock_guard<std::mutex> lk(mu_);
        const size_t before = routes_.size();
        routes_.erase(std::remove_if(routes_.begin(), routes_.end(), [&](const HomeDeviceRoute& r) {
            if (r.service == "ha") {
                return ha_fp.empty() || r.account_hash != ha_fp;
            }
            if (r.service == "yandex") {
                if (yiot_token_fp.empty() || r.account_hash != yiot_token_fp) return true;
                if (r.kind == "device" && blocked_yandex.count(r.target_hash) != 0) return true;
                return false;
            }
            return true;
        }), routes_.end());
        return routes_.size() != before;
    }

    // Удаляет привязки сервиса, чьи устройства/сценарии исчезли из полного живого списка текущего аккаунта.
    bool prune_missing_targets(const std::string& service,
                               const std::string& account_hash,
                               const std::set<std::string>& live_target_hashes) {
        if (account_hash.empty()) return false;
        std::lock_guard<std::mutex> lk(mu_);
        const size_t before = routes_.size();
        routes_.erase(std::remove_if(routes_.begin(), routes_.end(), [&](const HomeDeviceRoute& r) {
            if (r.service != service || r.account_hash != account_hash) return false;
            return live_target_hashes.count(r.target_hash) == 0;
        }), routes_.end());
        return routes_.size() != before;
    }

    // Возвращает только проверенные локально активные привязки (доступность, аккаунт, запреты и отсутствие конфликтов).
    std::vector<HomeDeviceRoute> active_routes(const HomeAssistantConfig& ha,
                                               const YandexIotConfig& yiot,
                                               size_t max_items = 16) const {
        const std::string ha_fp = ha_account_fingerprint(ha);
        const std::string yiot_fp = yandex_account_fingerprint(yiot);
        std::set<std::string> blocked_yandex;
        for (const auto& id : yiot.disabled_device_ids) {
            blocked_yandex.insert(target_fingerprint("yandex", "device", id));
        }

        std::vector<HomeDeviceRoute> valid;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& r : routes_) {
                if (r.service == "ha") {
                    if (ha_fp.empty() || r.account_hash != ha_fp) continue;
                } else if (r.service == "yandex") {
                    if (yiot_fp.empty() || r.account_hash != yiot_fp) continue;
                    if (r.kind == "device" && blocked_yandex.count(r.target_hash) != 0) continue;
                } else {
                    continue;
                }
                valid.push_back(r);
            }
        }

        // Исключаем неоднозначные привязки, когда одинаковые (kind, name, room) относятся к разным сервисам.
        std::map<std::string, std::set<std::string>> key_services;
        for (const auto& r : valid) {
            const std::string k = r.kind + "|" + normalize_match_key(r.name) + "|" + normalize_match_key(r.room);
            key_services[k].insert(r.service);
        }
        valid.erase(std::remove_if(valid.begin(), valid.end(), [&](const HomeDeviceRoute& r) {
            const std::string k = r.kind + "|" + normalize_match_key(r.name) + "|" + normalize_match_key(r.room);
            auto it = key_services.find(k);
            return it != key_services.end() && it->second.size() > 1;
        }), valid.end());

        std::sort(valid.begin(), valid.end(), [](const HomeDeviceRoute& a, const HomeDeviceRoute& b) {
            if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
            return a.hits > b.hits;
        });
        if (valid.size() > max_items) valid.resize(max_items);
        return valid;
    }

    // Ищет только те проверенные локально привязки, которые соответствуют конкретному поисковому запросу query.
    std::vector<HomeDeviceRoute> find_matching_routes(const std::string& query,
                                                      const HomeAssistantConfig& ha,
                                                      const YandexIotConfig& yiot,
                                                      const std::string& kind_filter = "",
                                                      size_t max_items = 4) const {
        if (normalize_match_key(query).empty()) return {};
        const auto all = active_routes(ha, yiot, kMaxStoredRoutes);
        std::vector<std::pair<int, HomeDeviceRoute>> scored;
        for (const auto& r : all) {
            if (!kind_filter.empty() && r.kind != kind_filter) continue;
            const int sc = match_query_score(query, r.name, r.room);
            if (sc > 0) scored.emplace_back(sc, r);
        }
        std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        std::vector<HomeDeviceRoute> out;
        for (const auto& item : scored) {
            out.push_back(item.second);
            if (out.size() >= max_items) break;
        }
        return out;
    }

    // Сериализует релевантные текущему query проверенные привязки как чистые данные без секретов, ID и команд.
    json::Value matched_routes_json(const std::string& query,
                                    const HomeAssistantConfig& ha,
                                    const YandexIotConfig& yiot,
                                    const std::string& kind_filter = "",
                                    size_t max_items = 4) const {
        using json::Value;
        Value arr = Value::make_arr();
        for (const auto& r : find_matching_routes(query, ha, yiot, kind_filter, max_items)) {
            Value item = Value::make_obj();
            item["service"] = Value::make_str(r.service == "ha" ? "home_assistant" : "yandex_iot");
            item["kind"] = Value::make_str(r.kind);
            item["name"] = Value::make_str(r.name);
            if (!r.room.empty()) item["room"] = Value::make_str(r.room);
            arr.push(std::move(item));
        }
        return arr;
    }

    // Возвращает число хранимых записей (для тестов и диагностики).
    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return routes_.size();
    }

private:
    mutable std::mutex mu_;
    std::vector<HomeDeviceRoute> routes_;
};

// Выполняет read-only поиск устройств и сценариев в Яндекс Умном доме, строго соблюдая disabled_device_ids.
template <typename HttpFn>
inline json::Value search_yandex_read_only(const YandexIotConfig& yiot,
                                           HttpFn&& http_fn,
                                           const std::string& query,
                                           bool scenarios_only,
                                           const std::atomic<bool>* abort_req = nullptr,
                                           json::Value* out_raw_info = nullptr) {
    using json::Value;
    Value out = Value::make_obj();
    out["service"] = Value::make_str("yandex_iot");
    out["checked"] = Value::make_bool(true);
    out["devices"] = Value::make_arr();
    out["scenarios"] = Value::make_arr();
    out["totalMatched"] = Value::make_int(0);
    out["ambiguous"] = Value::make_bool(false);

    if (!yandex_iot_is_configured(yiot)) {
        out["checked"] = Value::make_bool(false);
        out["ok"] = Value::make_bool(false);
        out["error"] = Value::make_str("Яндекс Умный дом не настроен или выключен.");
        return out;
    }

    auto info = yandex_iot_fetch_info_with(yiot, http_fn, abort_req, /*manage=*/false);
    if (!info.body.is_obj() || !info.body.get("ok") || !info.body.get("ok")->as_bool(false)) {
        out["ok"] = Value::make_bool(false);
        const std::string err = (info.body.is_obj() && info.body.get("error") && info.body.get("error")->is_str())
            ? info.body.get("error")->as_str()
            : "Ошибка обращения к Яндекс Умному дому";
        out["error"] = Value::make_str(err);
        return out;
    }
    if (out_raw_info) *out_raw_info = info.body;

    Value matched_devs = Value::make_arr();
    Value matched_scens = Value::make_arr();
    size_t exact_matches = 0;
    size_t total_matches = 0;

    if (!scenarios_only) {
        if (const auto* devs = info.body.get("devices"); devs && devs->is_arr()) {
            for (const auto& d : devs->arr_val) {
                if (!d.is_obj()) continue;
                const auto* did = d.get("id");
                if (!did || !did->is_str() || !yiot.allows_device(did->as_str())) continue;
                const std::string name = (d.get("name") && d.get("name")->is_str()) ? d.get("name")->as_str() : "";
                const std::string room = (d.get("room") && d.get("room")->is_str()) ? d.get("room")->as_str() : "";
                const std::string dtype = (d.get("type") && d.get("type")->is_str()) ? d.get("type")->as_str() : "";
                const int sc = match_query_score(query, name, room, detail::yandex_type_keywords(dtype));
                if (sc <= 0) continue;
                ++total_matches;
                if (sc >= 2) ++exact_matches;
                if (matched_devs.arr_val.size() < kMaxCrossSearchItems) matched_devs.push(d);
            }
        }
    }
    if (const auto* scens = info.body.get("scenarios"); scens && scens->is_arr()) {
        for (const auto& s : scens->arr_val) {
            if (!s.is_obj()) continue;
            const std::string name = (s.get("name") && s.get("name")->is_str()) ? s.get("name")->as_str() : "";
            const int sc = match_query_score(query, name, "", "сценарий сцена");
            if (sc <= 0) continue;
            ++total_matches;
            if (sc >= 2) ++exact_matches;
            if (matched_scens.arr_val.size() < kMaxCrossSearchItems) matched_scens.push(s);
        }
    }

    out["ok"] = Value::make_bool(true);
    out["devices"] = std::move(matched_devs);
    out["scenarios"] = std::move(matched_scens);
    out["totalMatched"] = Value::make_int(static_cast<int64_t>(total_matches));
    out["ambiguous"] = Value::make_bool(total_matches > 1 && exact_matches != 1);
    return out;
}

// Выполняет read-only поиск сущностей в Home Assistant с соблюдением разрешённых доменов ассистента.
template <typename HttpFn>
inline json::Value search_ha_read_only(const HomeAssistantConfig& ha,
                                       HttpFn&& http_fn,
                                       const std::string& domain,
                                       const std::string& query,
                                       bool scenes_and_scripts_only = false,
                                       const std::atomic<bool>* abort_req = nullptr,
                                       json::Value* out_raw_entities = nullptr) {
    using json::Value;
    Value out = Value::make_obj();
    out["service"] = Value::make_str("home_assistant");
    out["checked"] = Value::make_bool(true);
    out["entities"] = Value::make_arr();
    out["totalMatched"] = Value::make_int(0);
    out["ambiguous"] = Value::make_bool(false);

    if (!ha_is_configured(ha)) {
        out["checked"] = Value::make_bool(false);
        out["ok"] = Value::make_bool(false);
        out["error"] = Value::make_str("Home Assistant не настроен.");
        return out;
    }

    const std::string fetch_domain = scenes_and_scripts_only ? std::string() : domain;
    auto fetched = ha_fetch_states_with(ha, http_fn, fetch_domain, "", /*for_assistant=*/true, /*max_items=*/0, abort_req);
    if (!fetched.body.is_obj() || !fetched.body.get("ok") || !fetched.body.get("ok")->as_bool(false)) {
        out["ok"] = Value::make_bool(false);
        const std::string err = (fetched.body.is_obj() && fetched.body.get("error") && fetched.body.get("error")->is_str())
            ? fetched.body.get("error")->as_str()
            : "Ошибка обращения к Home Assistant";
        out["error"] = Value::make_str(err);
        if (fetched.body.is_obj() && fetched.body.get("detail") && fetched.body.get("detail")->is_str()) {
            out["detail"] = *fetched.body.get("detail");
        }
        return out;
    }

    const auto* ents = fetched.body.get("entities");
    if (out_raw_entities && ents && ents->is_arr()) *out_raw_entities = *ents;

    Value matched = Value::make_arr();
    size_t exact_matches = 0;
    size_t total_matches = 0;
    if (ents && ents->is_arr()) {
        for (const auto& e : ents->arr_val) {
            if (!e.is_obj()) continue;
            const std::string edom = (e.get("domain") && e.get("domain")->is_str()) ? e.get("domain")->as_str() : "";
            if (scenes_and_scripts_only && edom != "scene" && edom != "script") continue;
            const std::string name = (e.get("name") && e.get("name")->is_str()) ? e.get("name")->as_str() : "";
            const std::string area = (e.get("area") && e.get("area")->is_str()) ? e.get("area")->as_str() : "";
            const std::string dc = (e.get("device_class") && e.get("device_class")->is_str()) ? e.get("device_class")->as_str() : "";
            const std::string eid = (e.get("entity_id") && e.get("entity_id")->is_str()) ? e.get("entity_id")->as_str() : "";
            const int sc = match_query_score(query, name, area, detail::ha_domain_keywords(edom, dc) + " " + eid);
            if (sc <= 0) continue;
            ++total_matches;
            if (sc >= 2) ++exact_matches;
            if (matched.arr_val.size() < kMaxCrossSearchItems) matched.push(e);
        }
    }

    out["ok"] = Value::make_bool(true);
    out["entities"] = std::move(matched);
    out["totalMatched"] = Value::make_int(static_cast<int64_t>(total_matches));
    out["ambiguous"] = Value::make_bool(total_matches > 1 && exact_matches != 1);
    return out;
}

// Для именованного запроса проверяем оба настроенных источника: без второго
// списка нельзя отличить единственное совпадение от двух одноимённых устройств.
template <typename HttpFn>
inline json::Value ha_get_states_with_cross_search(const HomeAssistantConfig& ha,
                                                   const YandexIotConfig& yiot,
                                                   HttpFn&& http_fn,
                                                   const std::string& domain,
                                                   const std::string& query,
                                                   const std::atomic<bool>* abort_req = nullptr,
                                                   json::Value* out_yandex_raw = nullptr,
                                                   const HomeDeviceRouteStore* route_store = nullptr) {
    using json::Value;
    const std::string trimmed_q = ha_trim_copy(query);
    const std::string trimmed_d = ha_trim_copy(domain);
    const bool ha_cfg = ha_is_configured(ha);
    const bool yiot_cfg = yandex_iot_is_configured(yiot);
    const bool scenarios_only = (ha_utf8_lower(trimmed_d) == "scene" || ha_utf8_lower(trimmed_d) == "script");
    const std::string kind_filter = scenarios_only ? "scenario" : "";

    Value res;
    if (ha_cfg) {
        auto r = ha_fetch_states_with(ha, http_fn, trimmed_d, trimmed_q, /*for_assistant=*/true, /*max_items=*/60, abort_req);
        res = std::move(r.body);
    } else {
        res = ha_make_error("not_configured", "Home Assistant не настроен", 200).body;
    }

    const bool ha_ok = res.is_obj() && res.get("ok") && res.get("ok")->as_bool(false);
    const int64_t ha_matched = (res.is_obj() && res.get("totalMatched")) ? res.get("totalMatched")->as_int(0) : 0;

    if (route_store && !trimmed_q.empty()) {
        Value known = route_store->matched_routes_json(trimmed_q, ha, yiot, kind_filter);
        if (!known.arr_val.empty()) res["knownRoutes"] = std::move(known);
    }

    const bool need_cross = yiot_cfg && (!ha_ok || !trimmed_q.empty()) && !(abort_req && abort_req->load());

    if (!need_cross) {
        if (ha_ok && !trimmed_q.empty() && ha_matched > 1) {
            res["ambiguous"] = Value::make_bool(true);
            res["requiresClarification"] = Value::make_bool(true);
        }
        return res;
    }

    if (trimmed_q.empty() && !ha_ok) {
        Value others = Value::make_arr();
        others.push(Value::make_str("yandex_iot"));
        res["otherConfiguredServices"] = std::move(others);
        Value errs = Value::make_obj();
        errs["home_assistant"] = Value::make_str(res.get("error") ? res.get("error")->as_str() : "error");
        res["sourceErrors"] = std::move(errs);
        return res;
    }

    Value yres = search_yandex_read_only(yiot, http_fn, trimmed_q, scenarios_only, abort_req, out_yandex_raw);
    const bool y_ok = yres.get("ok") && yres.get("ok")->as_bool(false);
    const int64_t y_matched = yres.get("totalMatched") ? yres.get("totalMatched")->as_int(0) : 0;
    const bool y_ambig = yres.get("ambiguous") && yres.get("ambiguous")->as_bool(false);

    Value other_services = Value::make_obj();
    other_services["yandexIot"] = yres;
    res["otherServices"] = std::move(other_services);

    Value source_errors = Value::make_obj();
    if (!ha_ok) source_errors["home_assistant"] = Value::make_str(res.get("error") ? res.get("error")->as_str() : "error");
    if (!y_ok) source_errors["yandex_iot"] = Value::make_str(yres.get("error") ? yres.get("error")->as_str() : "error");
    if (!source_errors.obj_val.empty()) res["sourceErrors"] = std::move(source_errors);

    const bool both_matched = ha_ok && ha_matched > 0 && y_ok && y_matched > 0;
    if (ha_matched > 1) {
        res["ambiguous"] = Value::make_bool(true);
        res["requiresClarification"] = Value::make_bool(true);
    }
    if (both_matched) {
        res["multipleServicesMatched"] = Value::make_bool(true);
        res["ambiguous"] = Value::make_bool(true);
        res["requiresClarification"] = Value::make_bool(true);
    } else if (y_ok && y_matched > 0) {
        res["ambiguous"] = Value::make_bool(y_ambig);
        if (y_ambig) res["requiresClarification"] = Value::make_bool(true);
    }
    return res;
}

// Общая инвентаризация запрашивает только Яндекс, поиск прибора — также подключённый HA.
template <typename HttpFn>
inline json::Value yandex_iot_devices_with_cross_search(const YandexIotConfig& yiot,
                                                        const HomeAssistantConfig& ha,
                                                        HttpFn&& http_fn,
                                                        const std::string& query,
                                                        const std::atomic<bool>* abort_req = nullptr,
                                                        json::Value* out_yandex_full_raw = nullptr,
                                                        json::Value* out_ha_raw_entities = nullptr,
                                                        const HomeDeviceRouteStore* route_store = nullptr) {
    using json::Value;
    const std::string trimmed_q = ha_trim_copy(query);
    const bool yiot_cfg = yandex_iot_is_configured(yiot);
    const bool ha_cfg = ha_is_configured(ha);

    Value res;
    if (yiot_cfg) {
        auto info = yandex_iot_fetch_info_with(yiot, http_fn, abort_req, /*manage=*/false);
        res = std::move(info.body);
    } else {
        res = yandex_iot_detail::err_result_body("Яндекс Умный дом не настроен или выключен.");
        res["configured"] = Value::make_bool(false);
    }

    const bool y_ok = res.is_obj() && res.get("ok") && res.get("ok")->as_bool(false);
    if (y_ok && out_yandex_full_raw) *out_yandex_full_raw = res;

    int64_t y_matched = 0;
    bool y_ambig = false;
    if (y_ok && !trimmed_q.empty()) {
        Value filtered_devs = Value::make_arr();
        Value filtered_scens = Value::make_arr();
        size_t exact = 0;
        if (const auto* devs = res.get("devices"); devs && devs->is_arr()) {
            for (const auto& d : devs->arr_val) {
                if (!d.is_obj()) continue;
                const auto* did = d.get("id");
                if (!did || !did->is_str() || !yiot.allows_device(did->as_str())) continue;
                const std::string name = (d.get("name") && d.get("name")->is_str()) ? d.get("name")->as_str() : "";
                const std::string room = (d.get("room") && d.get("room")->is_str()) ? d.get("room")->as_str() : "";
                const std::string dtype = (d.get("type") && d.get("type")->is_str()) ? d.get("type")->as_str() : "";
                const int sc = match_query_score(trimmed_q, name, room, detail::yandex_type_keywords(dtype));
                if (sc <= 0) continue;
                ++y_matched;
                if (sc >= 2) ++exact;
                if (filtered_devs.arr_val.size() < kMaxCrossSearchItems) filtered_devs.push(d);
            }
        }
        if (const auto* scens = res.get("scenarios"); scens && scens->is_arr()) {
            for (const auto& s : scens->arr_val) {
                if (!s.is_obj()) continue;
                const std::string name = (s.get("name") && s.get("name")->is_str()) ? s.get("name")->as_str() : "";
                const int sc = match_query_score(trimmed_q, name, "", "сценарий сцена");
                if (sc <= 0) continue;
                ++y_matched;
                if (sc >= 2) ++exact;
                if (filtered_scens.arr_val.size() < kMaxCrossSearchItems) filtered_scens.push(s);
            }
        }
        y_ambig = (y_matched > 1 && exact != 1);
        res["query"] = Value::make_str(trimmed_q);
        res["devices"] = std::move(filtered_devs);
        res["scenarios"] = std::move(filtered_scens);
        res["totalMatched"] = Value::make_int(y_matched);
        res["ambiguous"] = Value::make_bool(y_ambig);
    }

    if (route_store && !trimmed_q.empty()) {
        Value known = route_store->matched_routes_json(trimmed_q, ha, yiot);
        if (!known.arr_val.empty()) res["knownRoutes"] = std::move(known);
    }

    const bool need_cross = ha_cfg && (!y_ok || !trimmed_q.empty()) && !(abort_req && abort_req->load());
    if (y_ambig) res["requiresClarification"] = Value::make_bool(true);
    if (!need_cross) {
        return res;
    }

    if (trimmed_q.empty() && !y_ok) {
        Value others = Value::make_arr();
        others.push(Value::make_str("home_assistant"));
        res["otherConfiguredServices"] = std::move(others);
        Value errs = Value::make_obj();
        errs["yandex_iot"] = Value::make_str(res.get("error") ? res.get("error")->as_str() : "error");
        res["sourceErrors"] = std::move(errs);
        return res;
    }

    Value hres = search_ha_read_only(ha, http_fn, "", trimmed_q, /*scenes_and_scripts_only=*/false, abort_req, out_ha_raw_entities);
    const bool h_ok = hres.get("ok") && hres.get("ok")->as_bool(false);
    const int64_t h_matched = hres.get("totalMatched") ? hres.get("totalMatched")->as_int(0) : 0;
    const bool h_ambig = hres.get("ambiguous") && hres.get("ambiguous")->as_bool(false);

    Value other_services = Value::make_obj();
    other_services["homeAssistant"] = hres;
    res["otherServices"] = std::move(other_services);

    Value source_errors = Value::make_obj();
    if (!y_ok) source_errors["yandex_iot"] = Value::make_str(res.get("error") ? res.get("error")->as_str() : "error");
    if (!h_ok) source_errors["home_assistant"] = Value::make_str(hres.get("error") ? hres.get("error")->as_str() : "error");
    if (!source_errors.obj_val.empty()) res["sourceErrors"] = std::move(source_errors);

    const bool both_matched = y_ok && y_matched > 0 && h_ok && h_matched > 0;
    if (both_matched) {
        res["multipleServicesMatched"] = Value::make_bool(true);
        res["ambiguous"] = Value::make_bool(true);
        res["requiresClarification"] = Value::make_bool(true);
    } else if (h_ok && h_matched > 0) {
        res["ambiguous"] = Value::make_bool(h_ambig);
        if (h_ambig) res["requiresClarification"] = Value::make_bool(true);
    }
    return res;
}

// Выполняет read-only поиск сценариев в подключённых сервисах (HA и/или Яндекс) при промахе в локальных сценариях.
template <typename HttpFn>
inline json::Value smart_home_scene_miss_with_cross_search(const HomeAssistantConfig& ha,
                                                           const YandexIotConfig& yiot,
                                                           HttpFn&& http_fn,
                                                           const std::string& scene_name,
                                                           const json::Value& local_scenarios,
                                                           const std::atomic<bool>* abort_req = nullptr,
                                                           json::Value* out_ha_raw_entities = nullptr,
                                                           json::Value* out_yandex_raw = nullptr,
                                                           const HomeDeviceRouteStore* route_store = nullptr) {
    using json::Value;
    Value res = Value::make_obj();
    res["ok"] = Value::make_bool(false);
    res["scenarios"] = local_scenarios;

    const bool ha_cfg = ha_is_configured(ha);
    const bool yiot_cfg = yandex_iot_is_configured(yiot);
    if (!ha_cfg && !yiot_cfg) {
        res["error"] = Value::make_str("Локальный сценарий не найден.");
        return res;
    }

    if (route_store && !scene_name.empty()) {
        Value known = route_store->matched_routes_json(scene_name, ha, yiot, "scenario");
        if (!known.arr_val.empty()) res["knownRoutes"] = std::move(known);
    }

    Value other = Value::make_obj();
    Value source_errors = Value::make_obj();
    int64_t total_candidates = 0;
    int services_with_matches = 0;
    bool any_ambig = false;

    if (ha_cfg) {
        Value hres = search_ha_read_only(ha, http_fn, "", scene_name, /*scenes_and_scripts_only=*/true, abort_req, out_ha_raw_entities);
        const bool h_ok = hres.get("ok") && hres.get("ok")->as_bool(false);
        const int64_t hm = hres.get("totalMatched") ? hres.get("totalMatched")->as_int(0) : 0;
        if (!h_ok) source_errors["home_assistant"] = Value::make_str(hres.get("error") ? hres.get("error")->as_str() : "error");
        if (hm > 0) {
            total_candidates += hm;
            ++services_with_matches;
            if (hres.get("ambiguous") && hres.get("ambiguous")->as_bool(false)) any_ambig = true;
        }
        other["homeAssistant"] = std::move(hres);
    }
    if (yiot_cfg) {
        Value yres = search_yandex_read_only(yiot, http_fn, scene_name, /*scenarios_only=*/true, abort_req, out_yandex_raw);
        const bool y_ok = yres.get("ok") && yres.get("ok")->as_bool(false);
        const int64_t ym = yres.get("totalMatched") ? yres.get("totalMatched")->as_int(0) : 0;
        if (!y_ok) source_errors["yandex_iot"] = Value::make_str(yres.get("error") ? yres.get("error")->as_str() : "error");
        if (ym > 0) {
            total_candidates += ym;
            ++services_with_matches;
            if (yres.get("ambiguous") && yres.get("ambiguous")->as_bool(false)) any_ambig = true;
        }
        other["yandexIot"] = std::move(yres);
    }

    res["otherServices"] = std::move(other);
    if (!source_errors.obj_val.empty()) res["sourceErrors"] = std::move(source_errors);

    const bool multi_services = services_with_matches > 1;
    const bool ambiguous = any_ambig || total_candidates > 1 || multi_services;
    res["multipleServicesMatched"] = Value::make_bool(multi_services);
    res["ambiguous"] = Value::make_bool(ambiguous);
    if (ambiguous) res["requiresClarification"] = Value::make_bool(true);

    if (total_candidates == 1 && !ambiguous) {
        res["error"] = Value::make_str("Локальный сценарий не найден; найден один кандидат в otherServices.");
    } else if (total_candidates > 1 || multi_services) {
        res["error"] = Value::make_str("Локальный сценарий не найден; найдено несколько кандидатов, требуется уточнение.");
    } else if (!res.get("sourceErrors")) {
        res["error"] = Value::make_str("Сценарий не найден ни локально, ни в подключённых сервисах.");
    } else {
        res["error"] = Value::make_str("Локальный сценарий не найден; при проверке подключённых сервисов возникли ошибки (см. sourceErrors).");
    }
    return res;
}

} // namespace openstation::home_routes
