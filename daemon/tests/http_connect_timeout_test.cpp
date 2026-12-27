#include "net/http_client.hpp"

#include <cassert>
#include <chrono>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace openstation {
// Синхронизация часов не нужна: соединение не выходит за пределы loopback.
bool ensure_sntp_time(int, bool) { return true; }
}

// Проверяем реальные TCP, TLS и HTTP. Короткий таймаут действует до рукопожатия, но не на ответ.
int main() {
    using namespace std::chrono;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(fd >= 0 && bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0);
    assert(listen(fd, 2) == 0);
    socklen_t len = sizeof(local);
    assert(getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) == 0);

    const auto address = "127.0.0.1:" + std::to_string(ntohs(local.sin_port)) + "/";
    openstation::HttpClientRequest request;
    request.url = "https://" + address;
    request.method = "POST";
    request.timeout_ms = 4000;
    request.connect_timeout_ms = 500;
    // TCP подключится, но сервер не отправит ServerHello.
    const auto start = steady_clock::now();
    const auto stalled = openstation::http_perform(request);
    assert(!stalled.ok && stalled.error == "TLS handshake timeout");
    assert(steady_clock::now() - start < seconds(3));
    const int first = accept(fd, nullptr, nullptr);
    assert(first >= 0);
    close(first);

    // После успешного подключения задержка ответа больше 500 мс допустима.
    request.url = "http://" + address;
    std::thread server([&] {
        const int client = accept(fd, nullptr, nullptr);
        char buffer[1024];
        assert(client >= 0 && recv(client, buffer, sizeof(buffer), 0) > 0);
        std::this_thread::sleep_for(milliseconds(850));
        constexpr char reply[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK";
        assert(send(client, reply, sizeof(reply) - 1, MSG_NOSIGNAL) == sizeof(reply) - 1);
        close(client);
    });
    const auto slow = openstation::http_perform(request);
    server.join();
    close(fd);
    assert(slow.ok && slow.status_code == 200 && slow.body == "OK");
}
