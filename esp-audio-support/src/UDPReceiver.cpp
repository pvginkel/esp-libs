#include "support.h"

#include "UDPReceiver.h"

#include <cerrno>
#include <cinttypes>

#include "defer.h"
#include "esp_heap_caps.h"

LOG_TAG(UDPReceiver);

// The receive loop and the handler, which for AudioPlayer places a packet in the stream buffer.
static constexpr uint32_t TASK_STACK_SIZE = 4096;

// How long a failed socket waits before it opens again.
static constexpr uint32_t RETRY_DELAY_MS = 1000;

// With the link down, every send fails, a few dozen a second, and esp-mdm ships every log line over
// MQTT. So a failed send logs at most once in this time, with the count since the last line.
static constexpr int64_t SEND_ERROR_LOG_INTERVAL_US = 10 * 1000 * 1000;

esp_err_t UDPReceiver::begin(const UDPReceiverConfig& config, Handler handler) {
    ESP_ASSERT_RETURN(!_task, ESP_ERR_INVALID_STATE);
    ESP_ASSERT_RETURN(handler && config.port > 0, ESP_ERR_INVALID_ARG);

    _config = config;
    _handler = std::move(handler);

    _buffer = (uint8_t*)heap_caps_malloc(MAX_DATAGRAM, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_ASSERT_RETURN(_buffer, ESP_ERR_NO_MEM);

    const auto created = xTaskCreatePinnedToCore([](void* arg) { ((UDPReceiver*)arg)->run(); }, "udp_receiver",
                                                 TASK_STACK_SIZE, this, config.task_priority, &_task, config.task_core);
    ESP_ASSERT_RETURN(created == pdPASS, ESP_ERR_NO_MEM);

    return ESP_OK;
}

UDPReceiverStats UDPReceiver::get_stats() const {
    return {
        .datagrams = _datagrams,
        .errors = _errors,
        .sent = _sent,
        .send_errors = _send_errors,
        .stack_spare_bytes = _task ? (uint32_t)uxTaskGetStackHighWaterMark(_task) : 0,
    };
}

bool UDPReceiver::send(const sockaddr_in& to, const void* data, size_t length) {
    auto lock = _socket_lock.take();

    // Without a bound socket, lwIP would bind one to a port of its own, and the peer would not know it.
    if (_socket < 0) {
        send_failed(to, ENOTCONN);
        return false;
    }

    if (sendto(_socket, data, length, 0, (const sockaddr*)&to, sizeof(to)) < 0) {
        send_failed(to, errno);
        return false;
    }

    _sent++;

    return true;
}

// Under the socket's lock.
void UDPReceiver::send_failed(const sockaddr_in& to, int error) {
    _send_errors++;
    _send_errors_unlogged++;

    const auto now = esp_timer_get_time();
    if (_send_error_logged_us && now - _send_error_logged_us < SEND_ERROR_LOG_INTERVAL_US) {
        return;
    }

    const auto ip = ntohl(to.sin_addr.s_addr);
    ESP_LOGE(TAG,
             "Sending from port %u to %" PRIu32 ".%" PRIu32 ".%" PRIu32 ".%" PRIu32 ":%u failed: errno %d; %" PRIu32
             " failed since the last line like this",
             _config.port, ip >> 24, (ip >> 16) & 0xff, (ip >> 8) & 0xff, ip & 0xff, ntohs(to.sin_port), error,
             _send_errors_unlogged);

    _send_errors_unlogged = 0;
    _send_error_logged_us = now;
}

void UDPReceiver::set_socket(int sock) {
    auto lock = _socket_lock.take();

    _socket = sock;
}

void UDPReceiver::run() {
    while (true) {
        receive();

        _errors++;

        ESP_LOGW(TAG, "Opening port %u again in %" PRIu32 " ms", _config.port, RETRY_DELAY_MS);

        vTaskDelay(pdMS_TO_TICKS(RETRY_DELAY_MS));
    }
}

// Opens the socket and hands on what it receives, until it fails.
void UDPReceiver::receive() {
    const auto sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Opening a socket failed: errno %d", errno);
        return;
    }
    // send() lets go of the socket before it closes.
    DEFER({
        set_socket(-1);
        close(sock);
    });

    const sockaddr_in address = {
        .sin_len = sizeof(sockaddr_in),
        .sin_family = AF_INET,
        .sin_port = htons(_config.port),
        .sin_addr = {.s_addr = htonl(INADDR_ANY)},
        .sin_zero = {},
    };

    if (bind(sock, (const sockaddr*)&address, sizeof(address)) < 0) {
        ESP_LOGE(TAG, "Binding port %u failed: errno %d", _config.port, errno);
        return;
    }

    // Bound, so send() may use it: a datagram from it leaves from the port.
    set_socket(sock);

    ESP_LOGI(TAG, "Listening on UDP port %u", _config.port);

    while (true) {
        sockaddr_in sender{};
        socklen_t sender_length = sizeof(sender);

        const auto length = recvfrom(sock, _buffer, MAX_DATAGRAM, 0, (sockaddr*)&sender, &sender_length);
        if (length < 0) {
            ESP_LOGE(TAG, "Receiving on port %u failed: errno %d", _config.port, errno);
            return;
        }

        _datagrams++;

        if (sender.sin_family == AF_INET) {
            _handler(sender, _buffer, (size_t)length);
        }
    }
}
