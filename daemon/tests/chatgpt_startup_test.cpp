#include "assistant/chatgpt_oauth.hpp"
#include "assistant/proxy_selector.hpp"
#include "net/http_client.hpp"
#include "test_directory.hpp"

#include <algorithm>
#include <cassert>
#include <fstream>
#include <iostream>

using namespace openstation;
using namespace openstation::chatgpt_oauth;

namespace {

std::function<HttpClientResponse(const HttpClientRequest&)> transport;

// Временная фиктивная запись OAuth, одинаковая для всех проверок. К сети тест не подключается.
struct Fixture {
    TestDirectory dir{"chatgpt-startup"};
    const std::string path = dir.path() + "/oauth.json";
    ChatGptOAuthManager manager;
    std::string key, model, error;
    std::vector<std::string> hosts;
    std::atomic<bool> cancel{false};

    // Используем только временный файл текущего теста, без реального хранилища учётных данных.
    explicit Fixture(const char* tokens = R"({"access_token":"test","account_id":"fake"})") {
        std::ofstream(path) << tokens;
        manager.init(path);
        assert(manager.is_logged_in());
    }

    // Вызываем рабочий путь выдачи ключа с подменённым HTTP-транспортом.
    bool mint(const std::string& proxy = "smart-auto", bool standby = false) {
        return manager.mint_realtime_ephemeral_key(kDefaultRealtimeModel, "marin", proxy,
                                                   key, model, hosts, error, &cancel, standby);
    }
};

// Имитируем успешный ответ без настоящего ключа.
HttpClientResponse success() {
    HttpClientResponse resp;
    resp.ok = true;
    resp.status_code = 201;
    resp.body = R"({"value":"fake"})";
    return resp;
}

// Неудачный DoH не должен приводить ко второму DNS-запросу перед WebSocket.
void test_direct_fallback_first() {
    Fixture f;
    int dns = 0;
    std::vector<std::string> tried;
    transport = [&](const HttpClientRequest& req) -> HttpClientResponse {
        assert(req.verify_tls && req.max_redirects == 0 && req.abort_req == &f.cancel);
        if (req.url != kCodexRealtimeClientSecretsUrl) {
            assert(req.headers.at("Content-Type") == "application/dns-message");
            assert(!req.headers.count("Authorization") && !req.headers.count("chatgpt-account-id"));
            assert(req.connect_timeout_ms == 0);
            ++dns;
            return {};
        }
        assert(req.method == "POST" && req.timeout_ms == 10000);
        assert(req.connect_timeout_ms == (req.connect_host.empty() ? 0 : 2500));
        tried.push_back(req.connect_host);
        return req.connect_host.empty() ? success() : HttpClientResponse{};
    };
    assert(f.mint());
    assert(dns == 1);
    assert(tried.size() >= 2 && tried.back().empty());
    assert(f.hosts.size() == tried.size() && f.hosts.front().empty());
    assert(std::equal(tried.begin(), tried.end() - 1, f.hosts.begin() + 1));
}

// Одна зависшая TLS-точка, затем исправный узел. Время синтетическое, тест не засыпает.
void test_cold_and_warm_startup() {
    Fixture f;
    int dns = 0, posts = 0, elapsed_ms = 0;
    std::string working;
    transport = [&](const HttpClientRequest& req) -> HttpClientResponse {
        if (req.url != kCodexRealtimeClientSecretsUrl) {
            ++dns;
            HttpClientResponse resp;
            resp.ok = true;
            resp.status_code = 200;
            resp.body = req.body;
            assert(resp.body.size() >= 12);
            resp.body[2] = '\x81'; resp.body[3] = '\x80'; resp.body[7] = 1;
            const unsigned char answer[] = {0xc0,12,0,1,0,1,0,0,0,30,0,4,192,0,2,40};
            resp.body.append(reinterpret_cast<const char*>(answer), sizeof(answer));
            elapsed_ms += 100;
            return resp;
        }
        ++posts;
        assert(req.verify_tls && req.timeout_ms == 10000 && !req.connect_host.empty());
        if (req.connect_host == "192.0.2.40") {
            elapsed_ms += req.connect_timeout_ms > 0 ? req.connect_timeout_ms : req.timeout_ms;
            return {};
        }
        if (working.empty()) working = req.connect_host;
        assert(req.connect_host == working);
        elapsed_ms += 700;
        return success();
    };
    assert(f.mint() && f.error.empty());
    assert(dns == 1 && posts == 2 && elapsed_ms == 3300);
    assert(f.hosts.front() == working && f.hosts.back().empty());
    elapsed_ms = 0;
    assert(f.mint() && f.error.empty());
    assert(dns == 1 && posts == 3 && elapsed_ms == 700);

    // Устаревший адрес больше не работает. Остальные маршруты остаются доступными.
    std::vector<std::string> attempts;
    transport = [&](const HttpClientRequest& req) {
        attempts.push_back(req.connect_host);
        auto resp = success();
        if (req.connect_host == working) resp.status_code = 503;
        return resp;
    };
    assert(f.mint() && f.error.empty());
    assert(attempts.size() == 2 && attempts[0] == working && attempts[1] == "192.0.2.40");
    assert(f.hosts.front() == attempts[1]);
}

// Фиксированный маршрут — одна попытка, прежний таймаут, никакого обращения к DoH.
void test_fixed_routes_and_failure() {
    Fixture f;
    for (const std::string mode : {"direct", "192.0.2.10"}) {
        const auto host = mode == "direct" ? "" : mode;
        int calls = 0;
        transport = [&](const HttpClientRequest& req) {
            ++calls;
            assert(req.url == kCodexRealtimeClientSecretsUrl && req.connect_host == host);
            assert(req.connect_timeout_ms == 0 && req.timeout_ms == 10000 && req.verify_tls);
            return calls == 1 ? success() : HttpClientResponse{};
        };
        assert(f.mint(mode) && f.hosts == std::vector<std::string>{host});
        assert(!f.mint(mode) && f.hosts.empty() && f.key.empty() && !f.error.empty());
        assert(calls == 2);
    }
}

// Отмена до запроса, на поиске адреса или при выдаче ключа не запускает резервный маршрут.
void test_abort() {
    for (int stop_after : {0, 1, 2}) {
        Fixture f;
        int calls = 0;
        f.cancel = stop_after == 0;
        transport = [&](const HttpClientRequest& req) {
            if (++calls == stop_after) f.cancel = true;
            return req.url == kCodexRealtimeClientSecretsUrl ? success() : HttpClientResponse{};
        };
        assert(!f.mint() && calls == stop_after);
        assert(f.key.empty() && f.hosts.empty() && f.error == "Отменено");
        assert(f.manager.status_json().get("realtimeState")->as_str() == "unknown");
    }
}

// Обычный запуск обновляет токены, но не теряет поколение. Резерв не запускает ротацию даже после 401.
void test_standby_refresh() {
    Fixture f(R"({"access_token":"old","refresh_token":"test-refresh","expires_at":1,"account_id":"fake"})");
    const auto first = f.manager.login_generation();
    assert(first != 0);
    int calls = 0;
    transport = [&](const HttpClientRequest& req) {
        auto resp = success();
        if (++calls == 1) {
            assert(req.url == kOAuthTokenUrl);
            resp.status_code = 200;
            resp.body = R"({"access_token":"new","refresh_token":"rotated","expires_in":3600})";
        } else {
            assert(req.url == kCodexRealtimeClientSecretsUrl);
            assert(req.headers.at("Authorization") == "Bearer new");
            if (calls == 3) resp.status_code = 401;
        }
        return resp;
    };
    assert(!f.mint("direct", true) && f.error == "standby_refresh_required" && calls == 0);
    assert(f.mint("direct") && calls == 2 && f.manager.login_generation() == first);
    assert(!f.mint("direct", true) && f.error == "standby_refresh_required" && calls == 3);
    assert(f.manager.login_generation() == first && f.mint("direct", true) && calls == 4);
    f.manager.init(f.path);
    assert(f.manager.login_generation() > first);
    f.manager.logout();
    assert(f.manager.login_generation() == 0);
    f.manager.init(f.path);
    assert(f.manager.login_generation() == 0);
}

// Ошибка или отмена в фоне не блокирует следующий активный диалог; уже действующий cooldown сохраняется.
void test_standby_isolation() {
    Fixture f;
    const auto first = f.manager.login_generation();
    int calls = 0;
    transport = [&](const HttpClientRequest& req) {
        assert(req.url == kCodexRealtimeClientSecretsUrl && req.abort_req == &f.cancel);
        auto resp = success();
        if (++calls == 1) resp.status_code = 403;
        if (calls == 2) f.cancel = true;
        if (calls == 4) f.manager.init(f.path);
        return resp;
    };
    assert(!f.mint("direct", true) && calls == 1);
    assert(!f.mint("direct", true) && calls == 2 && f.error == "Отменено");
    assert(f.manager.login_generation() == first && f.key.empty() && f.hosts.empty());
    assert(f.manager.status_json().get("realtimeState")->as_str() == "unknown");
    f.cancel = false;
    assert(f.mint("direct") && calls == 3);
    assert(!f.mint("direct", true) && calls == 4 && f.key.empty() && f.hosts.empty());
    assert(f.manager.login_generation() > first);
    f.manager.mark_realtime_unavailable("cooldown");
    assert(!f.mint("direct", true) && f.error == "cooldown" && calls == 4);
    f.manager.stop();
    assert(f.manager.login_generation() == 0);
}

// Успешный HTTP без ключа не должен запускать повторный POST или переключать основной диалог в fallback.
void test_standby_missing_key() {
    Fixture f;
    int calls = 0;
    transport = [&](const HttpClientRequest& req) {
        assert(req.url == kCodexRealtimeClientSecretsUrl);
        auto resp = success();
        if (++calls == 1) resp.body = R"({"session":{"model":"gpt-realtime-1.5"}})";
        return resp;
    };
    assert(!f.mint("direct", true) && calls == 1 && f.key.empty() && f.hosts.empty());
    assert(f.manager.status_json().get("realtimeState")->as_str() == "unknown");
    assert(f.mint("direct") && calls == 2);
    assert(f.manager.status_json().get("realtimeState")->as_str() == "ready");
}

// Ограничение подключения к серверу ключей не должно менять другие вызовы OAuth.
void test_transcription_unchanged() {
    Fixture f;
    transport = [](const HttpClientRequest& req) -> HttpClientResponse {
        assert(req.connect_timeout_ms == 0);
        if (req.url != kTranscribeUrl) return {};
        assert(req.timeout_ms == 12000 && req.verify_tls);
        auto resp = success();
        resp.status_code = 200;
        resp.body = R"({"text":"ok"})";
        return resp;
    };
    std::string result;
    assert(f.manager.transcribe_16k_pcm({1, 2}, "smart-auto", result, f.error, &f.cancel));
    assert(result == "ok");
}

} // namespace

namespace openstation {

// Только заглушки: в этом тестовом исполняемом файле нет сетевого транспорта и DNS.
HttpClientResponse http_perform(const HttpClientRequest& req) { return transport(req); }
std::string cached_proxy_address(const std::string&) { return {}; }
// Для обновления используем только фиктивные значения из тестовой записи.
std::string url_encode(const std::string& s) { return s; }

} // namespace openstation

// В каждой проверке свой кэш маршрутов.
int main() {
    test_direct_fallback_first();
    test_cold_and_warm_startup();
    test_fixed_routes_and_failure();
    test_abort();
    test_standby_refresh();
    test_standby_isolation();
    test_standby_missing_key();
    test_transcription_unchanged();
    std::cout << "chatgpt_startup_test PASSED\n";
}
