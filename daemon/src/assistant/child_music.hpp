#pragma once

#include "assistant/music_router.hpp"
#include "utils/text.hpp"

namespace openstation::child_music {
using json::Value;

// Оцениваем только явные метки поставщика/названия, не жанр и не имя исполнителя.
inline bool marked(const Value& value, unsigned depth = 0) {
    if (depth > 5) return true;
    if (value.is_arr()) {
        for (const auto& entry : value.arr_val) if (marked(entry, depth+1)) return true;
    }
    if (!value.is_obj()) return false;
    for (const auto& [key, entry] : value.obj_val) {
        if (entry.is_obj() || entry.is_arr()) {
            if (marked(entry, depth+1)) return true;
            continue;
        }
        const auto text = ascii_and_ru_lower(entry.as_str());
        if ((key == "explicit" || key == "isExplicit") &&
            (entry.as_bool() || entry.as_int() == 1 || text == "true" || text == "1")) return true;
        if ((key == "ageRestriction" || key == "ageLimit" || key == "age_rating") &&
            (entry.as_int() >= 18 || text == "18" || text == "18+")) return true;
        if ((key == "contentWarning" || key == "rating" || key == "explicit") &&
            (text == "explicit" || text == "18+")) return true;
        if (key == "title" || key == "trackTitle" || key == "query" || key == "label") {
            if (text.find("18+") != std::string::npos || text.find("[explicit]") != std::string::npos ||
                text.find("(explicit)") != std::string::npos) return true;
        }
    }
    return false;
}

inline bool starts_music(const std::string& action) {
    return action == "play" || action == "resume" || action == "play_pause" || action == "toggle" ||
           action == "next" || action == "prev" || action == "previous" || action == "queue_query" ||
           action.rfind("play_", 0) == 0;
}

// Не допускаем повторной попытки через незащищённый плеер, в том числе при старом APK.
inline Value denied(bool explicit_track = false) {
    auto error = music::error(explicit_track ? "explicit_blocked" : "child_filter_unavailable",
        explicit_track ? "Эта запись имеет маркировку 18+. Выберите другую музыку." :
                         "Плеер не подтвердил детский фильтр. Музыка не запущена.");
    error["handled"] = Value::make_bool(true);
    return error;
}

// Старый лаунчер не знает child_play, поэтому не сможет запустить трек, проигнорировав флаг.
template<class Rpc>
Value play(Value args, std::string operation, const std::string& preferred, Rpc&& rpc) {
    if (marked(args)) return denied(true);
    auto service = music::str(args, "service");
    if (service.empty()) service = music::str(args, "provider");
    if (service.empty()) service = preferred;
    if (service != "yandex" && service != "yandex_music" && service != "Яндекс Музыка") return denied();
    if (operation == "previous") operation = "prev";
    if (operation == "toggle") operation = "play_pause";
    if (operation == "resume") operation = "play";
    if (!starts_music(operation) || operation == "queue_query") return denied();
    args["action"] = Value::make_str("child_play");
    args["operation"] = Value::make_str(operation);
    auto answer = rpc(std::move(args));
    if (!music::success(answer)) return denied(music::str(answer,"errorCode") == "explicit_blocked");
    answer["service"] = Value::make_str("yandex");
    answer["handled"] = Value::make_bool(true);
    answer["stopSession"] = Value::make_bool(true);
    answer["silent"] = Value::make_bool(true);
    return answer;
}
} // namespace openstation::child_music
