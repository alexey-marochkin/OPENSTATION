#include "assistant/home_device_routes.hpp"
#include <cassert>
#include <cstdlib>

using namespace openstation;
using namespace openstation::home_routes;
using json::Value;

namespace {

// Оба источника — локальные фикстуры. Любая попытка управления во время поиска ломает тест.
struct Services {
    int ha_reads = 0, yandex_reads = 0;
    bool ha_has_light = false, yandex_failed = false;

    HttpClientResponse operator()(const HttpClientRequest& req) {
        assert(req.method == "GET");
        HttpClientResponse r;
        r.ok = true;
        r.status_code = 200;
        if (req.url == "https://ha.invalid/api/states") {
            ++ha_reads;
            r.body = ha_has_light ? R"([{"entity_id":"light.one","state":"on","attributes":{"friendly_name":"Люстра","area":"Кухня"}}])" : "[]";
        } else {
            ++yandex_reads;
            assert(req.url == "https://api.iot.yandex.net/v1.0/user/info");
            if (yandex_failed) r.status_code = 401;
            r.body = R"({"rooms":[{"id":"room","name":"Гостиная"}],"devices":[
                {"id":"unit-one","name":"Люстра","room":"room","type":"devices.types.light"},
                {"id":"hidden-unit","name":"Люстра","type":"devices.types.light"}],"scenarios":[]})";
        }
        return r;
    }
};

// Доступность инструментов проверяем непосредственно в каталоге, не только в подсказке модели.
void catalog(bool ha, bool yandex) {
    AssistantConfig cfg;
    ToolCatalogOptions opts;
    opts.include_home_assistant = ha;
    opts.include_yandex_iot = yandex;
    for (const char* provider : {"openai", "gemini"}) {
        auto declarations = build_tool_decls(cfg, provider, Value::make_arr(), opts);
        std::set<std::string> names;
        for (const auto& decl : declarations.arr_val) names.insert(decl.get("name")->as_str());
        for (const char* name : {"ha_get_states", "ha_list_services", "ha_get_history", "ha_get_statistics", "ha_call_service"})
            assert(bool(names.count(name)) == ha);
        for (const char* name : {"yandex_iot_devices", "yandex_iot_control"})
            assert(bool(names.count(name)) == yandex);
        assert(names.count("smart_home_scene") && names.count("zigbee_list_devices"));
    }
    const auto prompt = build_system_prompt_text(cfg, false, {}, {}, 1735732800, opts);
    assert((prompt.find("ha_get_states") != std::string::npos) == ha);
    assert((prompt.find("ha_list_services") != std::string::npos) == ha);
    assert((prompt.find("knownRoutes") != std::string::npos) == (ha && yandex));
    assert((prompt.find("yandex_iot_devices") != std::string::npos) == yandex);
}

// Связь с прибором сохраняется только после явного подтверждения требуемой операции.
void check_action() {
    Value reply;
    assert(json::Parser::parse(R"({"ok":true,"response":{"status":"ok","devices":[{"id":"unit-one","capabilities":[{"type":"devices.capabilities.on_off","state":{"instance":"on","action_result":{"status":"DONE"}}}]}]}})", reply));
    const auto check = [&]{ return verify_yandex_action_result(reply, "unit-one", "devices.capabilities.on_off", "on"); };
    assert(check().confirmed_done);
    assert(!verify_yandex_action_result(reply, "unit-two", "devices.capabilities.on_off", "on").confirmed_done);
    assert(!verify_yandex_action_result(reply, "unit-one").confirmed_done);
    assert(!verify_yandex_action_result(reply, "unit-one", "devices.capabilities.range", "brightness").confirmed_done);
    auto& device = reply["response"]["devices"].arr_val[0];
    auto& cap = device["capabilities"].arr_val[0];
    auto& result = cap["state"]["action_result"];
    device["action_result"] = result;
    cap["state"].obj_val.erase("instance");
    assert(!check().confirmed_done);
    cap["state"]["instance"] = Value::make_str("on");
    cap.obj_val.erase("type");
    assert(!check().confirmed_done);
    cap["type"] = Value::make_str("devices.capabilities.on_off");
    result["status"] = Value::make_str("ERROR");
    result["error_message"] = Value::make_str("private-device-info");
    YandexIotConfig cfg;
    cfg.enabled = true;
    cfg.token = "fake-yandex";
    auto http = [&](const HttpClientRequest&) {
        HttpClientResponse r;
        r.ok = true;
        r.status_code = 200;
        r.body = reply["response"].dump(-1);
        return r;
    };
    for (const char* code : {"DEVICE_NOT_FOUND", "FORBIDDEN"}) {
        result["error_code"] = Value::make_str(code);
        const auto raw = check();
        assert(!raw.confirmed_done && raw.explicit_error && raw.not_found_or_denied && raw.error_code == code);
        assert(raw.error_message.find("private-device-info") == std::string::npos);
        const auto response = yandex_iot_control_with(cfg, http, "unit-one", "devices.capabilities.on_off", "on", Value::make_bool(true));
        assert(response.http_status == 502 && response.body.get("errorCode") && response.body.get("errorCode")->as_str() == code);
        const auto failure = verify_yandex_action_result(response.body, "unit-one", "devices.capabilities.on_off", "on");
        assert(!failure.confirmed_done && failure.explicit_error && failure.not_found_or_denied && failure.error_code == code);
        assert(failure.error_message == response.body.get("error")->as_str());
        assert(!verify_yandex_action_result(reply, "unit-two", "devices.capabilities.on_off", "on").not_found_or_denied);
        assert(!verify_yandex_action_result(reply, "unit-one", "devices.capabilities.range", "on").not_found_or_denied);
        assert(!verify_yandex_action_result(reply, "unit-one", "devices.capabilities.on_off", "brightness").not_found_or_denied);
    }
    device["action_result"] = cap["action_result"] = result;
    result["status"] = Value::make_str("DONE");
    assert(check().confirmed_done && !check().not_found_or_denied);
    reply.obj_val.erase("response");
    assert(!check().confirmed_done);
    reply["ok"] = Value::make_bool(false);
    reply["error"] = Value::make_str("DEVICE_NOT_FOUND в ответе другого устройства");
    reply["errorCode"] = Value::make_str("TIMEOUT");
    assert(check().explicit_error && !check().not_found_or_denied);
    reply.obj_val.erase("errorCode");
    assert(!check().not_found_or_denied);
    cfg.disabled_device_ids.insert("unit-one");
    const auto disabled = yandex_iot_control_with(cfg, http, "unit-one", "devices.capabilities.on_off", "on", Value::make_bool(true));
    assert(disabled.http_status == 403 && verify_yandex_action_result(disabled.body, "unit-one").not_found_or_denied);
}
} // namespace

int main() {
    for (bool ha : {false,true}) for (bool y : {false,true}) catalog(ha, y);
    check_action();
    HomeAssistantConfig ha{"https://ha.invalid", "fake-ha"};
    YandexIotConfig y;
    y.enabled = true;
    y.token = "fake-yandex";
    y.disabled_device_ids.insert("hidden-unit");
    assert(!ha_is_configured({}) && ha_is_configured(ha) && yandex_iot_is_configured(y));
    assert(home_assistant_summary(ha).find("ha.invalid") == std::string::npos);
    assert(home_assistant_diagnostics(ha).dump(-1).find(ha.token) == std::string::npos);
    Services services;
    auto http = [&](const HttpClientRequest& req) { return services(req); };
    auto disabled = y;
    disabled.enabled = false;
    const auto unavailable = yandex_iot_devices_with_cross_search(disabled, {}, http, "люстру");
    assert(!unavailable.get("ok")->as_bool() && unavailable.get("configured")->as_bool());
    assert(!unavailable.get("enabled")->as_bool() && services.yandex_reads == 0);
    const auto single = yandex_iot_devices_with_cross_search(y, {}, http, "люстру");
    assert(services.ha_reads == 0 && services.yandex_reads == 1);
    assert(single.get("totalMatched")->as_int() == 1 && single.dump(-1).find("hidden-unit") == std::string::npos);
    const auto cross = ha_get_states_with_cross_search(ha, y, http, "light", "Люстра");
    assert(services.ha_reads == 1 && services.yandex_reads == 2);
    assert(cross.get("otherServices")->get("yandexIot")->get("devices")->arr_val.size() == 1);
    assert(cross.dump(-1).find("hidden-unit") == std::string::npos);
    services.ha_has_light = true;
    for (auto result : {ha_get_states_with_cross_search(ha, y, http, "light", "Люстра"),
                        yandex_iot_devices_with_cross_search(y, ha, http, "Люстра")}) {
        assert(result.get("multipleServicesMatched")->as_bool() && result.get("requiresClarification")->as_bool());
    }
    services.yandex_failed = true;
    const auto reverse = yandex_iot_devices_with_cross_search(y, ha, http, "Люстра");
    assert(!reverse.get("ok")->as_bool() && reverse.get("sourceErrors")->get("yandex_iot"));
    assert(reverse.get("otherServices")->get("homeAssistant")->get("totalMatched")->as_int() == 1);

    char tmp[] = "/tmp/openstation-home-XXXXXX";
    assert(::mkdtemp(tmp));
    const auto path = std::string(tmp) + "/routes";
    HomeDeviceRouteStore routes, reloaded;
    const auto account = yandex_account_fingerprint(y);
    const auto target = target_fingerprint("yandex", "device", "unit-one");
    assert(routes.record_verified_success("yandex", "device", "Люстра", "Гостиная", account, target));
    assert(routes.save(path));
    struct stat attr{};
    assert(::stat(path.c_str(), &attr) == 0 && (attr.st_mode & 0777) == 0600);
    assert(reloaded.load(path));
    auto hint = reloaded.matched_routes_json("люстру", ha, y);
    assert(hint.arr_val.size() == 1 && hint.arr_val.front().get("service")->as_str() == "yandex_iot");
    for (const auto& secret : {account, target, y.token, std::string("unit-one")})
        assert(hint.dump(-1).find(secret) == std::string::npos);
    auto changed = y;
    changed.token = "other-account";
    assert(reloaded.active_routes(ha, changed).empty());
    y.disabled_device_ids.insert("unit-one");
    assert(reloaded.active_routes(ha, y).empty());
    assert(reloaded.sync_with_config(ha, y) && reloaded.size() == 0);
    assert(::unlink(path.c_str()) == 0 && ::rmdir(tmp) == 0);
}
