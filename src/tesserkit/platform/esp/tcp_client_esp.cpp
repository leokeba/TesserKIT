// TcpStreams on esp-tls and lwIP sockets. A connection's name lookup, TCP
// connect and TLS handshake block, so each runs in a short-lived task of its
// own; then the socket goes non-blocking, and the owner's task reads and
// writes it, sleeping in wait()'s select() between. An eventfd ends that
// select() early: wake(), and each connection's attempt as it ends.
#if defined(ESP_PLATFORM)

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <vector>

#include "tesser/platform.h"
#include "tesserkit/platform.h"
#include "tesserkit/platform/esp/esp_internal.h"

#include "esp_crt_bundle.h"
#include "esp_tls.h"
#include "esp_vfs_eventfd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

namespace tesserkit {

namespace {

// The connecting task's stack: an mbedTLS handshake's, as the release
// check's (firmware.cpp, 8 KB); a plain connection needs the lookup's.
constexpr uint32_t kTlsTaskStack = 8192;
constexpr uint32_t kPlainTaskStack = 4096;
// The most one TLS write offers mbedTLS: what a stream keeps when the socket
// doesn't take the record whole (mbedTLS must be offered the same bytes again).
constexpr size_t kTlsWriteChunk = 2048;

class EspTcpClient;

// A connection, shared by its stream and, while it connects, its task: the
// last of them to let go closes it.
struct Connection {
    EspTcpClient* client = nullptr;
    std::string host;
    uint16_t port = 0;
    bool tls = false;
    uint32_t timeoutMs = 0;
    tesser::Reservation memory;
    esp_tls_t* session = nullptr;
    std::atomic<int> fd{-1};
    std::atomic<TcpStream::State> state{TcpStream::State::Connecting};
    std::atomic<bool> unsent{false};  // write() took bytes the socket hasn't
    std::string error;  // written before state becomes Closed, read after
    bool released = false;  // its stream is gone (under the client's lock)

    ~Connection() {
        if (session) esp_tls_conn_destroy(session);  // closes the socket
    }

    void close(const char* why) {
        if (state.load() == TcpStream::State::Closed) return;
        error = why;
        fd.store(-1);
        if (session) {
            esp_tls_conn_destroy(session);
            session = nullptr;
        }
        memory.release();
        state.store(TcpStream::State::Closed);
    }
};

class EspTcpClient : public TcpClient {
public:
    EspTcpClient() { lock_ = xSemaphoreCreateMutex(); }

    std::unique_ptr<TcpStream> connect(const char* host, uint16_t port, bool tls, uint32_t timeoutMs,
                                       tesser::Reservation memory) override;

    void wait(uint32_t timeoutMs, UdpSocket* udp) override {
        int wakeFd = wakeFd_.load();
        if (wakeFd < 0) wakeFd = openWake();
        fd_set readable, writable;
        FD_ZERO(&readable);
        FD_ZERO(&writable);
        int top = -1;
        auto watch = [&](int fd, fd_set& set) {
            if (fd < 0) return;
            FD_SET(fd, &set);
            if (fd > top) top = fd;
        };
        watch(wakeFd, readable);
        int udpFd = udp ? esp::udpWaitFd(*udp) : -1;
        watch(udpFd, readable);
        if (lock_) {
            xSemaphoreTake(lock_, portMAX_DELAY);
            for (Connection* c : open_) {
                int fd = c->fd.load();
                watch(fd, readable);
                if (c->unsent.load()) watch(fd, writable);
            }
            xSemaphoreGive(lock_);
        }
        timeval tv = {};
        tv.tv_sec = static_cast<time_t>(timeoutMs / 1000);
        tv.tv_usec = static_cast<suseconds_t>((timeoutMs % 1000) * 1000);
        if (top < 0) {
            vTaskDelay(pdMS_TO_TICKS(timeoutMs));  // nothing to watch (no eventfd)
            return;
        }
        int n = select(top + 1, &readable, &writable, nullptr, &tv);
        if (n > 0 && wakeFd >= 0 && FD_ISSET(wakeFd, &readable)) {
            uint64_t count = 0;
            ssize_t got = read(wakeFd, &count, sizeof(count));  // back to 0
            (void)got;
        }
    }

    void wake() override {
        int fd = wakeFd_.load();
        if (fd < 0) fd = openWake();
        if (fd < 0) return;
        uint64_t one = 1;
        ssize_t put = write(fd, &one, sizeof(one));
        (void)put;
    }

    // The connections wait() watches: from the end of their handshake to
    // their stream's end. A connection whose stream let go while it
    // connected isn't taken (false): it closes as its task ends.
    bool adopt(Connection* c, int fd) {
        if (!lock_) return false;
        xSemaphoreTake(lock_, portMAX_DELAY);
        bool taken = !c->released;
        if (taken) {
            c->fd.store(fd);
            open_.push_back(c);
            c->state.store(TcpStream::State::Open);
        }
        xSemaphoreGive(lock_);
        return taken;
    }

    // No longer watched; with `released`, its stream is gone, so it is
    // never adopted either.
    void forget(Connection* c, bool released) {
        if (!lock_) return;
        xSemaphoreTake(lock_, portMAX_DELAY);
        if (released) c->released = true;
        for (size_t i = 0; i < open_.size(); i++) {
            if (open_[i] == c) {
                open_.erase(open_.begin() + static_cast<long>(i));
                break;
            }
        }
        xSemaphoreGive(lock_);
    }

private:
    int openWake() {
        if (!lock_) return -1;
        xSemaphoreTake(lock_, portMAX_DELAY);
        int fd = wakeFd_.load();
        if (fd < 0) {
            esp_vfs_eventfd_config_t config = ESP_VFS_EVENTD_CONFIG_DEFAULT();
            esp_err_t err = esp_vfs_eventfd_register(&config);
            // Registered already (by the application, or another user): fine.
            if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) fd = eventfd(0, 0);
            if (fd < 0) tesser::logError("tesserkit: no eventfd for TcpClient::wake() (%s)", esp_err_to_name(err));
            wakeFd_.store(fd);
        }
        xSemaphoreGive(lock_);
        return fd;
    }

    SemaphoreHandle_t lock_ = nullptr;
    std::atomic<int> wakeFd_{-1};
    std::vector<Connection*> open_;  // under lock_
};

class EspTcpStream : public TcpStream {
public:
    explicit EspTcpStream(std::shared_ptr<Connection> c) : c_(std::move(c)) {}

    ~EspTcpStream() override {
        free(unsent_);
        c_->client->forget(c_.get(), true);
        // A connection still connecting closes as its task ends (the task
        // holds it too, and won't open it now); an open one closes here.
        if (c_->state.load() == State::Open) c_->close("closed");
    }

    State state() override { return c_->state.load(); }

    std::string error() override { return c_->state.load() == State::Closed ? c_->error : std::string(); }

    int read(uint8_t* buf, size_t cap) override {
        if (c_->state.load() != State::Open) return c_->state.load() == State::Closed ? -1 : 0;
        if (cap == 0) return 0;
        int fd = c_->fd.load();
        if (!c_->tls) {
            ssize_t n = recv(fd, buf, cap, MSG_DONTWAIT);
            if (n > 0) return static_cast<int>(n);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
            end(n == 0 ? "closed by the server" : "receive failed");
            return -1;
        }
        if (push() < 0) return -1;
        ssize_t n = esp_tls_conn_read(c_->session, buf, cap);
        if (n > 0) return static_cast<int>(n);
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
        end(n == 0 ? "closed by the server" : "TLS receive failed");
        return -1;
    }

    int write(const uint8_t* data, size_t len) override {
        if (c_->state.load() != State::Open) return c_->state.load() == State::Closed ? -1 : 0;
        if (len == 0) return 0;
        if (!c_->tls) {
            ssize_t n = send(c_->fd.load(), data, len, MSG_DONTWAIT);
            if (n >= 0) return static_cast<int>(n);
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            end("send failed");
            return -1;
        }
        int pushed = push();
        if (pushed <= 0) return pushed;  // still waiting, or closed
        size_t offer = len < kTlsWriteChunk ? len : kTlsWriteChunk;
        ssize_t n = esp_tls_conn_write(c_->session, data, offer);
        if (n > 0) return static_cast<int>(n);
        if (n != ESP_TLS_ERR_SSL_WANT_READ && n != ESP_TLS_ERR_SSL_WANT_WRITE) {
            end("TLS send failed");
            return -1;
        }
        // mbedTLS wants these same bytes again once the socket has room (it
        // may hold their record already): keep them, and count them taken.
        if (!unsent_) unsent_ = static_cast<uint8_t*>(malloc(kTlsWriteChunk));
        if (!unsent_) {
            end("no memory to send");
            return -1;
        }
        memcpy(unsent_, data, offer);
        unsentLen_ = offer;
        c_->unsent.store(true);
        return static_cast<int>(offer);
    }

private:
    // Offers mbedTLS the bytes it asked for again: 1 once none are left, 0
    // while the socket still has no room, -1 if the stream closed.
    int push() {
        while (unsentLen_ > 0) {
            ssize_t n = esp_tls_conn_write(c_->session, unsent_, unsentLen_);
            if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
            if (n <= 0) {
                end("TLS send failed");
                return -1;
            }
            // A record shorter than what was offered: the rest is new bytes.
            size_t sent = static_cast<size_t>(n) < unsentLen_ ? static_cast<size_t>(n) : unsentLen_;
            memmove(unsent_, unsent_ + sent, unsentLen_ - sent);
            unsentLen_ -= sent;
        }
        c_->unsent.store(false);
        return 1;
    }

    void end(const char* why) {
        c_->client->forget(c_.get(), false);
        c_->close(why);
    }

    std::shared_ptr<Connection> c_;
    uint8_t* unsent_ = nullptr;  // kTlsWriteChunk bytes, from the first short write
    size_t unsentLen_ = 0;
};

void connectTask(void* arg) {
    auto* held = static_cast<std::shared_ptr<Connection>*>(arg);
    Connection* c = held->get();
    esp_tls_cfg_t cfg = {};
    cfg.timeout_ms = static_cast<int>(c->timeoutMs);
    if (c->tls) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    } else {
        cfg.is_plain_tcp = true;
    }
    esp_tls_t* session = esp_tls_init();
    const char* why = "no memory for the connection";
    if (session) {
        int r = esp_tls_conn_new_sync(c->host.c_str(), static_cast<int>(c->host.size()), c->port, &cfg, session);
        int fd = -1;
        if (r == 1 && esp_tls_get_conn_sockfd(session, &fd) == ESP_OK && fd >= 0) {
            // mbedTLS's socket layer reports WANT_READ for a non-blocking
            // socket that has nothing, rather than waiting.
            int flags = fcntl(fd, F_GETFL, 0);
            fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            c->session = session;
            c->memory.settle();
            c->client->adopt(c, fd);  // unless its stream let go meanwhile
            session = nullptr;
            why = nullptr;
        } else {
            esp_tls_error_handle_t e = nullptr;
            int code = 0, flags = 0;
            if (esp_tls_get_error_handle(session, &e) == ESP_OK && e) {
                esp_tls_get_and_clear_last_error(e, &code, &flags);
            }
            why = c->tls ? "TLS connection failed" : "connection failed";
            if (code != 0) {
                char text[80];
                snprintf(text, sizeof(text), "%s (%s, -0x%x)", why, c->tls ? "TLS" : "TCP",
                         static_cast<unsigned>(-code));
                c->error = text;
            }
        }
    }
    if (session) esp_tls_conn_destroy(session);
    if (why) {
        if (c->error.empty()) c->error = why;
        c->memory.release();
        c->state.store(TcpStream::State::Closed);
    }
    EspTcpClient* client = c->client;
    delete held;  // the connection closes here if its stream is gone
    client->wake();
    vTaskDelete(nullptr);
}

std::unique_ptr<TcpStream> EspTcpClient::connect(const char* host, uint16_t port, bool tls, uint32_t timeoutMs,
                                                 tesser::Reservation memory) {
    auto c = std::make_shared<Connection>();
    c->client = this;
    c->host = host;
    c->port = port;
    c->tls = tls;
    c->timeoutMs = timeoutMs;
    c->memory = std::move(memory);
    auto* held = new std::shared_ptr<Connection>(c);
    if (xTaskCreate(connectTask, "tk_connect", tls ? kTlsTaskStack : kPlainTaskStack, held, 2, nullptr) != pdPASS) {
        delete held;
        return nullptr;
    }
    return std::unique_ptr<TcpStream>(new EspTcpStream(std::move(c)));
}

}  // namespace

TcpClient* espTcpClient() {
    static EspTcpClient client;
    return &client;
}

}  // namespace tesserkit

#endif
