// MQTT on ESP-IDF's esp-mqtt (a component of ESP-IDF 5, espressif/mqtt from
// the component registry since ESP-IDF 6). esp-mqtt runs its own task and
// reconnects by itself; its events are posted to the device. Messages go
// through a queue to a publishing task of the session's (both end with it,
// freeing their memory): esp_mqtt_client_publish()
// blocks on the network, and esp-mqtt's own queue (enqueue()) sends one
// message per pass of its task, which waits up to a second for input.
#if defined(ESP_PLATFORM)

#include "tesser/platform.h"
#include "tesserkit/platform.h"

#if __has_include("mqtt_client.h")

#include <cstdio>
#include <errno.h>
#include <string.h>

#include <atomic>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_tls_errors.h"
#include "mqtt_client.h"
#include "sdkconfig.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

namespace tesserkit {

namespace {

constexpr uint64_t kOutboxLimit = 8 * 1024;  // esp-mqtt's: QoS 1 subscriptions and the will
constexpr size_t kQueueLength = 32;           // messages waiting for the publishing task
constexpr size_t kQueueBytes = 16 * 1024;     // and their bytes

// A session's state, shared with esp-mqtt's task through the event handler
// and with its publishing task, which frees it once its client is destroyed,
// when no handler can run any more.
struct Session {
    int32_t id = 0;
    EventSink sink;
    std::string willTopic, willPayload;
    std::vector<std::string> subscriptions;
    std::string error;  // the last error, told with the next disconnection
    std::atomic<bool> live{true};
    std::atomic<bool> connected{false};
    std::atomic<size_t> queuedBytes{0};
    std::atomic<uint32_t> droppedMessages{0};  // received messages refused for want of room, warned with the count
    esp_mqtt_client_handle_t handle = nullptr;
    QueueHandle_t queue = nullptr;  // messages for its publishing task
    // The session's bytes (Mqtt's reservation): released with the session,
    // once its task and buffers are freed, so a restart's new session can't
    // count on the heap the old one still holds while it tears down.
    tesser::Reservation memory;
};

// A queued message: its strings, moved in from the device's task, and their
// bytes in the byte budget while they wait.
struct Message {
    std::string topic, payload;
    bool retain;
    tesser::Reservation held;
};

void finish(Session* s);

// A session's publishing task: publishes what the device's task queued, in
// order, blocking on the network here rather than there. Once the session
// is stopped, it ends it (finish()), and with it the task and the queue:
// nothing of a session outlives it.
void publishTask(void* arg) {
    Session* s = static_cast<Session*>(arg);
    while (s->live.load()) {
        Message* m = nullptr;
        if (xQueueReceive(s->queue, &m, pdMS_TO_TICKS(100)) != pdTRUE || !m) continue;
        if (s->live.load() && s->connected.load()) {
            esp_mqtt_client_publish(s->handle, m->topic.c_str(), m->payload.data(), static_cast<int>(m->payload.size()), 0,
                                    m->retain ? 1 : 0);
        }
        s->queuedBytes.fetch_sub(m->topic.size() + m->payload.size());
        delete m;  // and its reservation
    }
    // Stopped: what is still queued isn't sent.
    Message* m = nullptr;
    while (xQueueReceive(s->queue, &m, 0) == pdTRUE) delete m;
    finish(s);
    vTaskDelete(nullptr);
}

void post(Session* s, Event::Type type, std::string text = std::string(), std::string data = std::string()) {
    if (!s->live.load()) return;
    Event e;
    e.type = type;
    e.value = s->id;
    e.text = std::move(text);
    e.data = std::move(data);
    s->sink(std::move(e));
}

std::string describe(const esp_mqtt_error_codes_t* e) {
    if (!e) return "error";
    if (e->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        switch (e->connect_return_code) {
            case MQTT_CONNECTION_REFUSE_PROTOCOL: return "refused: protocol version";
            case MQTT_CONNECTION_REFUSE_ID_REJECTED: return "refused: client ID rejected";
            case MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE: return "refused: broker unavailable";
            case MQTT_CONNECTION_REFUSE_BAD_USERNAME: return "refused: bad user name or password";
            case MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED: return "refused: not authorized";
            default: return "refused by the broker";
        }
    }
    if (e->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
        if (e->esp_transport_sock_errno) return std::string("can't reach the broker: ") + strerror(e->esp_transport_sock_errno);
        switch (e->esp_tls_last_esp_err) {
            case ESP_OK: break;
            case ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME: return "can't resolve the broker's name";
            case ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT: return "the broker didn't answer";
            default: {
                // The name is a lookup table (CONFIG_ESP_ERR_TO_NAME_LOOKUP)
                // that a build may leave out, leaving "UNKNOWN ERROR": carry
                // the code in hex too, so the message stays useful either way.
                char hex[16];
                std::snprintf(hex, sizeof hex, " (0x%04X)", static_cast<unsigned>(e->esp_tls_last_esp_err));
                return std::string("can't reach the broker: ") + esp_err_to_name(e->esp_tls_last_esp_err) + hex;
            }
        }
        return "can't reach the broker";
    }
    if (e->error_type == MQTT_ERROR_TYPE_SUBSCRIBE_FAILED) return "subscription refused";
    return "error";
}

void onEvent(void* arg, esp_event_base_t, int32_t id, void* data) {
    Session* s = static_cast<Session*>(arg);
    auto* ev = static_cast<esp_mqtt_event_handle_t>(data);
    switch (static_cast<esp_mqtt_event_id_t>(id)) {
        case MQTT_EVENT_CONNECTED:
            // The session's buffers (TLS's too) are allocated: the heap
            // shows them. Only this task touches the reservation until
            // finish(), which runs once it has ended.
            s->memory.settle();
            s->connected.store(true);
            s->error.clear();
            // A clean session forgets subscriptions: again on each connection.
            for (const std::string& f : s->subscriptions) esp_mqtt_client_subscribe(ev->client, f.c_str(), 1);
            post(s, Event::Type::MqttConnected);
            break;
        case MQTT_EVENT_DISCONNECTED:
            s->connected.store(false);
            post(s, Event::Type::MqttDisconnected, s->error.empty() ? "connection lost" : s->error);
            break;
        case MQTT_EVENT_ERROR:
            s->memory.settle();  // the attempt is over: what it took isn't about to be taken
            s->error = describe(ev->error_handle);
            // A failed connection attempt: say why at once.
            if (!s->connected.load()) post(s, Event::Type::MqttDisconnected, s->error);
            break;
        case MQTT_EVENT_DATA: {
            // Messages larger than the client's buffer come in pieces: not
            // commands, ignored.
            if (ev->current_data_offset == 0 && ev->data_len == ev->total_data_len) {
                // The copies below are plain allocations on esp-mqtt's task,
                // and on ESP-IDF without exceptions an exhausted heap aborts
                // it: their bytes are reserved from the byte budget first, as
                // publish() and the Wi-Fi scan reserve theirs. A broker
                // publishing to a node at a low heap drops the message,
                // counted and warned, rather than aborting the node.
                size_t bytes = static_cast<size_t>(ev->topic_len) + static_cast<size_t>(ev->data_len) + 2;
                tesser::Reservation room = tesser::reserveBytes(bytes, false);
                if (room) {
                    post(s, Event::Type::MqttMessage, std::string(ev->topic, static_cast<size_t>(ev->topic_len)),
                         std::string(ev->data, static_cast<size_t>(ev->data_len)));
                } else {
                    uint32_t n = s->droppedMessages.fetch_add(1) + 1;
                    tesser::logWarning("tesserkit: no memory for the MQTT message on %.*s (%u bytes): %u dropped",
                                       ev->topic_len, ev->topic, static_cast<unsigned>(bytes),
                                       static_cast<unsigned>(n));
                }
            }
            break;
        }
        default:
            break;
    }
}

// Publishes the will, disconnects and frees the session, its reservation
// last. Blocking: in its publishing task.
void finish(Session* s) {
    if (s->connected.load()) {
        esp_mqtt_client_publish(s->handle, s->willTopic.c_str(), s->willPayload.data(),
                                static_cast<int>(s->willPayload.size()), 0, 1);
        esp_mqtt_client_disconnect(s->handle);
    }
    esp_mqtt_client_destroy(s->handle);
    vQueueDelete(s->queue);
    delete s;
}

class EspMqtt : public MqttClient {
public:
    explicit EspMqtt(esp_err_t (*attach)(void*)) : attach_(attach) {}

    int32_t start(const MqttConfig& c, EventSink sink, tesser::Reservation memory) override {
        stop();
        Session* s = new Session();
        s->id = ++sessions_;
        s->sink = std::move(sink);
        s->memory = std::move(memory);
        s->willTopic = c.willTopic;
        s->willPayload = c.willPayload;
        s->subscriptions = c.subscriptions;
        // esp-mqtt copies the configuration's strings.
        esp_mqtt_client_config_t cfg = {};
        cfg.broker.address.uri = c.uri.c_str();
        cfg.broker.verification.crt_bundle_attach = attach_;
        if (!c.user.empty()) cfg.credentials.username = c.user.c_str();
        if (!c.password.empty()) cfg.credentials.authentication.password = c.password.c_str();
        cfg.credentials.client_id = c.clientId.c_str();
        cfg.session.last_will.topic = s->willTopic.c_str();
        cfg.session.last_will.msg = s->willPayload.c_str();
        cfg.session.last_will.msg_len = static_cast<int>(s->willPayload.size());
        cfg.session.last_will.qos = 1;
        cfg.session.last_will.retain = 1;
        cfg.session.keepalive = 30;
        cfg.network.reconnect_timeout_ms = 5000;
        cfg.outbox.limit = kOutboxLimit;
        s->handle = esp_mqtt_client_init(&cfg);
        s->queue = xQueueCreate(kQueueLength, sizeof(Message*));
        if (!s->handle || !s->queue) {
            if (s->handle) esp_mqtt_client_destroy(s->handle);
            if (s->queue) vQueueDelete(s->queue);
            delete s;
            return 0;
        }
        esp_mqtt_client_register_event(s->handle, MQTT_EVENT_ANY, onEvent, s);
        if (esp_mqtt_client_start(s->handle) != ESP_OK ||
            xTaskCreate(publishTask, "tk_mqtt_pub", 4096, s, 4, nullptr) != pdPASS) {
            esp_mqtt_client_destroy(s->handle);
            vQueueDelete(s->queue);
            delete s;
            return 0;
        }
        session_ = s;
        return s->id;
    }

    void stop() override {
        Session* s = session_;
        session_ = nullptr;
        if (!s) return;
        // Its publishing task ends it: esp_mqtt_client_destroy() waits for
        // esp-mqtt's task, which may be in a connection attempt for seconds,
        // not in the device's task.
        s->live.store(false);
    }

    bool connectedNow(bool& connected) override {
        Session* s = session_;
        if (!s) return false;
        connected = s->connected.load();
        return true;
    }

    bool publish(std::string topic, std::string payload, bool retain) override {
        Session* s = session_;
        if (!s || !s->connected.load()) return false;
        size_t bytes = topic.size() + payload.size();
        if (s->queuedBytes.load() + bytes > kQueueBytes) return false;
        // Up to 16 KB can wait here: counted in the byte budget, and
        // refused when the heap is near its floor rather than growing the
        // queue into it. The strings are already allocated (moved in, not
        // copied): settled at once.
        tesser::Reservation held = tesser::memoryBudget().reserve(bytes + sizeof(Message), 0, false);
        if (!held) return false;
        held.settle();
        Message* m = new Message{std::move(topic), std::move(payload), retain, std::move(held)};
        s->queuedBytes.fetch_add(bytes);
        if (xQueueSend(s->queue, &m, 0) != pdTRUE) {
            s->queuedBytes.fetch_sub(bytes);
            delete m;
            return false;
        }
        return true;
    }

private:
    esp_err_t (*attach_)(void*);
    Session* session_ = nullptr;  // the device's task's
    int32_t sessions_ = 0;
};

}  // namespace

MqttClient* espMqtt() {
    static EspMqtt client(nullptr);
    return &client;
}

// Only referenced through Mqtt::tls(), so the certificate bundle is linked
// only by applications that call it.
MqttClient* espMqttTls() {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    static EspMqtt client(esp_crt_bundle_attach);
    return &client;
#else
    return espMqtt();
#endif
}

}  // namespace tesserkit

#else  // no esp-mqtt in this build

namespace tesserkit {
MqttClient* espMqtt() { return nullptr; }
MqttClient* espMqttTls() { return nullptr; }
}  // namespace tesserkit

#endif
#endif
