#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "Mutex.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

// The configuration of a UDPReceiver.
struct UDPReceiverConfig {
    uint16_t port = 11106;
    // The receiver's task. Above the output's, so a burst of packets drains from lwIP's queue before it
    // overflows (Intercom's finding H5).
    UBaseType_t task_priority = 8;
    BaseType_t task_core = tskNO_AFFINITY;
};

// What a UDPReceiver has counted since it began.
struct UDPReceiverStats {
    // Datagrams received and handed on.
    uint32_t datagrams{};
    // Times the socket failed to open, to bind or to receive. Each closes it and opens it again a
    // second later.
    uint32_t errors{};
    // Datagrams send() sent, and the ones it could not: no socket was bound, or lwIP refused it.
    uint32_t sent{};
    uint32_t send_errors{};
    // The least stack its task has had spare, in bytes.
    uint32_t stack_spare_bytes{};
};

// A UDP port on IPv4, read on its own task: each datagram goes to the handler, with its sender.
//
// The task opens the socket, binds it to the port on every interface, and blocks on it. A failure
// closes it and opens it again a second later, so a receiver begun before the network is up binds once
// it is.
//
// send() sends from the same socket, so a datagram leaves from the bound port. A peer that matches
// what it receives against the port it sends to, as IntercomServer does with an intercom's microphone,
// needs that.
class UDPReceiver {
public:
    // The largest datagram it takes: what fits a 1500-byte MTU. A longer one is cut to this.
    static constexpr size_t MAX_DATAGRAM = 1472;

    // A datagram and its sender, on the receiver's task. `data` is valid during the call only.
    using Handler = std::function<void(const sockaddr_in& sender, const uint8_t* data, size_t length)>;

private:
    UDPReceiverConfig _config;
    Handler _handler;
    uint8_t* _buffer{};
    TaskHandle_t _task{};
    // The bound socket, or -1 while there is none. The task sets it, and send() uses it, under the lock,
    // so a send never meets a socket that is closing.
    Mutex _socket_lock;
    int _socket{-1};
    // The send errors since the last line that logged one, and when that was. Under the lock.
    uint32_t _send_errors_unlogged{};
    int64_t _send_error_logged_us{};
    std::atomic<uint32_t> _datagrams{};
    std::atomic<uint32_t> _errors{};
    std::atomic<uint32_t> _sent{};
    std::atomic<uint32_t> _send_errors{};

public:
    UDPReceiver() = default;
    UDPReceiver(const UDPReceiver&) = delete;
    UDPReceiver& operator=(const UDPReceiver&) = delete;

    // Starts the task, which opens the port.
    esp_err_t begin(const UDPReceiverConfig& config, Handler handler);

    // Sends a datagram to `to` from the bound port. Any task may call it, at any time. False when no
    // socket is bound, before begin() or while the task opens it again, or when lwIP refuses it. Each
    // such failure counts in get_stats(), and the log has a line for them at most once in 10 s.
    bool send(const sockaddr_in& to, const void* data, size_t length);

    bool is_started() const { return _task != nullptr; }
    UDPReceiverStats get_stats() const;
    const UDPReceiverConfig& get_config() const { return _config; }

private:
    void run();
    void receive();
    void set_socket(int sock);
    void send_failed(const sockaddr_in& to, int error);
};
