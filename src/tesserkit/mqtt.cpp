#include "tesserkit/mqtt.h"

#include <stdio.h>
#include <string.h>

#include <algorithm>

#include "tesser/json_writer.h"
#include "tesserkit/limits.h"

namespace tesserkit {

using tesser::Access;
using tesser::Check;
using tesser::Status;

namespace {

constexpr uint32_t kSettleMs = 1000;  // settings edited field by field: one restart
constexpr uint32_t kRetryMs = 10000;  // a client that couldn't start
constexpr uint32_t kCheckMs = 1000;   // the session's state read back
constexpr int kAnnouncePerTick = 4;   // discovery shares the queue with the states
// Reserved before what the device's task builds, in TesserAPI's byte budget:
// past the heap, operator new aborts it (2026-10-30, a classic ESP32 on full
// with Bluetooth). Short of them discovery waits, a state is dropped, and a
// command is dropped and counted.
constexpr size_t kStateBytes = 512;      // one state's payload
constexpr size_t kConfigBytes = 2048;    // one discovery config, in one block
constexpr size_t kDiscoverBytes = 4096;  // the lists of paths and topics
constexpr size_t kCommandBytes = 1024;   // a command's fixed copies: the prefix, the closure, the reply's document and out

bool startsWith(const std::string& s, const char* prefix) { return s.compare(0, strlen(prefix), prefix) == 0; }

Check topicPart(const std::string& v) {
    bool ok = v.find_first_of("+#") == std::string::npos && (v.empty() || (v.front() != '/' && v.back() != '/'));
    return ok ? limits::length<limits::kSecret>(v)
              : Check::fail(Status::InvalidValue, "no + or #, and no slash at either end");
}

#if !defined(TESSERKIT_NO_HOME_ASSISTANT)
// Presentation metadata, where the build keeps it (none with TESSER_NO_UI).
const char* labelOf(const tesser::Node& n) {
    const char* label = n.meta() ? n.meta()->label() : nullptr;
    return label ? label : n.name();
}

tesser::UiHint hintOf(const tesser::Node& n, const char* key) {
    return n.meta() ? n.meta()->hint(key) : tesser::UiHint{};
}

// Home Assistant's object id for a path: "/led/on" → "led_on".
std::string objectId(const std::string& path) {
    std::string id;
    for (char c : path) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (ok) {
            id.push_back(c);
        } else if (!id.empty() && id.back() != '_') {
            id.push_back('_');
        }
    }
    while (!id.empty() && id.back() == '_') id.pop_back();
    return id;
}

// The Home Assistant component a node becomes, or null (docs/DESIGN.md
// section 5.8). `writable`: the broker's clients (User) may write it.
const char* componentOf(const tesser::Node& n, bool writable) {
    if (hintOf(n, "hidden")) return nullptr;
    if (n.type() == tesser::NodeType::Action) {
        return writable && !static_cast<const tesser::ActionNode&>(n).argKind() ? "button" : nullptr;
    }
    if (n.type() != tesser::NodeType::Value) return nullptr;
    const auto& v = static_cast<const tesser::ValueNode&>(n);
    if (v.isSecret()) return nullptr;
    writable = writable && v.writable();
    switch (v.kind()) {
        case tesser::ValueKind::Boolean: return writable ? "switch" : "binary_sensor";
        case tesser::ValueKind::Integer:
        case tesser::ValueKind::Number: return writable ? "number" : "sensor";
        case tesser::ValueKind::String:
            if (!writable) return "sensor";
            return v.options() ? "select" : "text";
    }
    return nullptr;
}

#endif
}  // namespace

Mqtt& Mqtt::enable(bool on) {
    enabled_ = on;
    return *this;
}

Mqtt& Mqtt::broker(const char* uri, const char* user, const char* password) {
    uri_ = uri ? uri : "";
    user_ = user ? user : "";
    password_ = password ? password : "";
    return *this;
}

Mqtt& Mqtt::prefix(const char* p) {
    prefix_ = p ? p : "";
    return *this;
}

Mqtt& Mqtt::publish(const char* path, uint32_t intervalMs) {
    if (publish_.size() < kMaxPublish) publish_.push_back({path ? path : "", intervalMs});
    return *this;
}

Mqtt& Mqtt::homeAssistant(bool on, const char* discoveryPrefix) {
    homeAssistant_ = on;
    discoveryPrefix_ = discoveryPrefix ? discoveryPrefix : "";
    return *this;
}

Mqtt& Mqtt::tls() {
    Platform& p = dev_.platform();
    if (!p.mqtt) p.mqtt = espMqttTls();
    return *this;
}

std::string Mqtt::topicPrefix() const { return prefix_.empty() ? "tesser/" + dev_.hostname() : prefix_; }

std::string Mqtt::topic(const std::string& path) const {
    std::string t = topicPrefix();
    size_t start = 0;
    while (start < path.size() && path[start] == '/') start++;
    if (start < path.size()) t.append("/").append(path, start, std::string::npos);
    return t;
}

void Mqtt::describe(tesser::Object& o) {
    o.annotate(TESSER_META(
        label("MQTT")
        .ui("icon", "link")
        .ui("group", "Integrations")
        .ui("summary", "status/connected")
        .doc("Publishes parts of the tree to a broker, and takes writes from it"))).writeAccess(Access::Admin);
    settings_.clear();
    settings_.add(&o.value("enabled", enabled_).persist());
    settings_.add(&o.value("uri", uri_)
                       .validate([](const std::string& v) {
                           if (!(v.empty() || startsWith(v, "mqtt://") || startsWith(v, "mqtts://") ||
                                 startsWith(v, "ws://") || startsWith(v, "wss://"))) {
                               return Check::fail(Status::InvalidValue, "mqtt://, mqtts://, ws:// or wss://");
                           }
                           return limits::length<limits::kUri>(v);
                       })
                       .persist()
                       .annotate(TESSER_META(label("Broker")))
                       .ui("placeholder", "mqtt://broker.local:1883"));
    settings_.add(
        &o.value("user", user_).validate(limits::atMost<limits::kSecret>).persist()
            .annotate(TESSER_META(label("User name"))));
    settings_.add(
        &o.value("password", password_).validate(limits::atMost<limits::kLongSecret>).secret().persist());
    settings_.add(&o.value("clientId", clientId_)
                       .validate(limits::atMost<limits::kSecret>)
                       .persist()
                       .annotate(TESSER_META(
                           label("Client ID")
                           .ui("placeholder", "the hostname")
                           .ui("perNode")
                           .ui("advanced"))));
    settings_.add(&o.value("prefix", prefix_)
                       .validate(topicPart)
                       .persist()
                       .annotate(TESSER_META(
                           label("Topic prefix")
                           .ui("placeholder", "tesser/<hostname>")
                           .ui("perNode")
                           .ui("advanced"))));
    publishNode_ = &o.list("publish", publish_,
                           [this](tesser::Object& e, MqttPublish& p) {
                               e.value("path", p.path)
                                   .validate([this](const std::string& v) {
                                       // Before the service starts the tree may be
                                       // incomplete: a boot load keeps what it stored.
                                       if (v.size() > limits::kPath) return limits::length<limits::kPath>(v);
                                       return v.empty() || !commander_ || v == "/" || resolves(dev_.api(), v)
                                                  ? Check::ok()
                                                  : Check::fail(Status::NotFound, "no such node");
                                   })
                                   .annotate(TESSER_META(ui("placeholder", "/sys/status")));
                               e.value("interval", p.interval).annotate(TESSER_META(range(0, 86400000).unit("ms")));
                           })
                        .maxSize(kMaxPublish)
                        .persist()
                        .annotate(TESSER_META(
                            label("Published")
                            .doc("Subtrees published as retained topics, one per leaf, at most once per interval")));
    discoverySettings_.clear();
#if !defined(TESSERKIT_NO_HOME_ASSISTANT)
    discoverySettings_.add(&o.value("homeAssistant", homeAssistant_)
                                .persist()
                                .annotate(TESSER_META(
                                    label("Home Assistant")
                                    .doc("Announces the published values and actions to Home Assistant (MQTT discovery)"))));
    discoverySettings_.add(&o.value("discoveryPrefix", discoveryPrefix_)
                                .validate([](const std::string& v) {
                                    return v.empty() ? Check::fail(Status::InvalidValue, "empty")
                                                     : v.size() > limits::kName ? limits::length<limits::kName>(v)
                                                                                : topicPart(v);
                                })
                                .persist()
                                .annotate(TESSER_META(
                                    label("Discovery prefix")
                                    .ui("visibleWhen", "homeAssistant=true")
                                    .ui("advanced"))));
    discoverySettings_.add(publishNode_);
#endif
    auto& s = o.object("status").annotate(TESSER_META(label("Status")));
    status_ = &s;
    s.value("connected", static_cast<const bool&>(connected_));
    s.value("error", static_cast<const std::string&>(error_)).annotate(TESSER_META(label("Last error")));
    s.value("published", static_cast<const uint32_t&>(published_))
        .annotate(TESSER_META(label("Messages published"))).watch();
    s.value("dropped", static_cast<const uint32_t&>(dropped_))
        .annotate(TESSER_META(label("Messages dropped").ui("advanced"))).watch();
    s.value("missed", static_cast<const uint32_t&>(missed_))
        .annotate(TESSER_META(
            label("Commands missed")
            .doc("Received while the device's queue was full, and dropped")
            .ui("advanced")))
        .watch();
#if !defined(TESSERKIT_NO_HOME_ASSISTANT)
    entitiesNode_ = &s.value("entities", static_cast<const uint32_t&>(entities_))
                         .annotate(TESSER_META(
                             label("Home Assistant entities")
                             .ui("visibleWhen", "../homeAssistant=true")));
#endif
    lost_ = &o.event("lost").annotate(TESSER_META(label("Connection lost").ui("toast", "warn").ui("hidden")));
}

void Mqtt::start() {
    Platform& p = dev_.platform();
    if (!p.mqtt) p.mqtt = espMqtt();
    client_ = p.mqtt;
    if (!client_) tesser::logError("tesserkit: Mqtt has no MQTT client in this build");
    commander_.reset(new tesser::LocalClient(dev_.api()));
    commander_->setAccess(Access::User);  // the broker's clients aren't the device's admins
    settings_.seen();
    hostnameGen_ = dev_.hostnameGeneration();
    publishGen_ = publishNode_->generation();
    discoverySettings_.seen();
}

void Mqtt::tick(uint32_t nowMs) {
    missed_ = dev_.mqttMessagesDropped();
    if (commander_) commander_->process();
    for (Bridge& b : bridges_) b.client->process();
    if (settings_.changed()) {
        restart_ = true;
        changedAtMs_ = nowMs;
    }
    // A new hostname (a rename through /sys/name, or its own setting): the
    // default prefix and client ID follow it, and so do the session's will
    // and subscriptions, which only a new session changes. Discovery's
    // topics and ids always have it: announced again, the old configs
    // emptied (discover()).
    uint32_t hostGen = dev_.hostnameGeneration();
    if (hostGen != hostnameGen_) {
        hostnameGen_ = hostGen;
        if (prefix_.empty() || clientId_.empty()) {
            restart_ = true;
            changedAtMs_ = nowMs;
        } else if (connected_) {
            discover();
        }
    }
    if (restart_ && nowMs - changedAtMs_ >= kSettleMs) {
        restart_ = false;
        tried_ = false;
        disconnect();
    }
    bool wanted = enabled_ && !uri_.empty() && client_ && !restart_;
    bool online = dev_.state() == State::Online || dev_.onlineMs() > 0;
    if (!session_ && wanted && online && (!tried_ || nowMs - triedAtMs_ >= kRetryMs)) {
        tried_ = true;
        triedAtMs_ = nowMs;
        connect();
    }
    uint32_t pubGen = publishNode_->generation();
    if (pubGen != publishGen_) {
        publishGen_ = pubGen;
        if (connected_) {
            unbridge();
            bridge();
        }
    }
    if (discoverPending_ && connected_ && static_cast<int32_t>(nowMs - discoverAtMs_) >= 0) {
        discoverPending_ = false;
        discover();
    }
    if ((discoverySettings_.changed() || discoverDue_) && connected_) {
        discoverPending_ = false;  // announced now, not at the connection's delay
        discover();
    }
    // The session's state, read back once a second: its events pass
    // through the device's bounded queue, which can lose them (a burst of
    // other events while the task stalls). Without this a lost
    // MqttConnected left the bridge down for the whole session.
    bool now = false;
    if (session_ && nowMs - checkedAtMs_ >= kCheckMs && client_->connectedNow(now)) {
        checkedAtMs_ = nowMs;
        if (now != connected_) {
            if (now) {
                onConnected();
            } else {
                onDisconnected(std::string());
            }
        }
    }
    if (connected_) announce();
}

void Mqtt::event(const Event& e) {
    switch (e.type) {
        case Event::Type::MqttConnected:
            if (e.value == session_) onConnected();
            return;
        case Event::Type::MqttDisconnected:
            if (e.value == session_) onDisconnected(e.text);
            return;
        case Event::Type::MqttMessage:
            if (e.value == session_ && connected_) command(e.text, e.data);
            return;
        default:
            return;
    }
}

void Mqtt::onConnected() {
    if (connected_) return;
    connected_ = true;
    status_->changed();
    setError("");
    send(topicPrefix() + "/status", "online", true);
    bridge();
    scheduleDiscover();
}

void Mqtt::scheduleDiscover() {
    // The connect burst first: the status, the bridge and the subscriptions
    // go out now, and the discovery configs (which build in this task) wait
    // kDiscoveryDelayMs, past the boot's heap floor (docs/DESIGN.md §5.8).
    // A change mid-session still announces at once (tick()); only a fresh
    // connection defers. loopMs() is the round's time, as for every timer
    // stamped from event().
    discoverPending_ = true;
    discoverAtMs_ = dev_.loopMs() + kDiscoveryDelayMs;
}

void Mqtt::onDisconnected(const std::string& why) {
    if (!why.empty()) setError(why);
    discoverPending_ = false;  // a deferred discovery dies with its session
    if (!connected_) return;
    connected_ = false;
    status_->changed();
    unbridge();
    // Not stopped here: the broker or the network went.
    if (why.empty()) {
        lost_->emit();
    } else {
        lost_->emit(why);
    }
}

void Mqtt::connect() {
    MqttConfig c;
    c.uri = uri_;
    c.user = user_;
    c.password = password_;
    c.clientId = clientId_.empty() ? dev_.hostname() : clientId_;
    std::string pre = topicPrefix();
    c.willTopic = pre + "/status";
    c.willPayload = "offline";
    // "<prefix>/<path>/set" for paths 1 to kMaxSetDepth levels deep: a "#"
    // filter would bring back every retained topic published.
    std::string filter = pre;
    for (int i = 0; i < kMaxSetDepth; i++) {
        filter += "/+";
        c.subscriptions.push_back(filter + "/set");
    }
    // The session's memory, from the byte budget (kTlsBytes for TLS,
    // kSessionBytes plain): refused, the client isn't started, and the next
    // try comes after kRetryMs. The client holds it until the session has
    // ended, after a restart's stop() too, so two sessions never count on
    // the same heap.
    tesser::Reservation memory;
    if (!reserveTls(uri_, memory)) {
        setError("not enough free memory for TLS now (about 52 KB needed)");
        return;
    }
    if (!memory) memory = tesser::reserveBytes(kSessionBytes);
    if (!memory) {
        setError("not enough free memory for MQTT now (about 20 KB needed)");
        return;
    }
    Device& dev = dev_;
    session_ = client_->start(c, [&dev](Event ev) { dev.post(std::move(ev)); }, std::move(memory));
    if (!session_) setError("the MQTT client didn't start");
}

void Mqtt::disconnect() {
    unbridge();
    discoverPending_ = false;
    if (session_) client_->stop();
    session_ = 0;
    if (connected_) {
        connected_ = false;
        status_->changed();
    }
}

void Mqtt::bridge() {
    tesser::Api& api = dev_.api();
    for (const MqttPublish& p : publish_) {
        if (p.path.empty()) continue;
        Bridge b;
        b.path = p.path;
        b.client.reset(new tesser::LocalClient(api));  // Admin: what to publish is the admin's choice
        tesser::LocalClient* c = b.client.get();
        c->onNotification([this, c](JsonObjectConst env) {
            std::string path = env["path"] | "/";
            const char* op = env["op"] | "";
            if (strcmp(op, "event") == 0) {
                tesser::Reservation room = tesser::reserveBytes(kStateBytes);
                if (!room) {
                    dropped_++;
                    return;
                }
                std::string payload;
                serializeJson(env["body"], payload);
                send(topic(path), std::move(payload), false);
                return;
            }
            publishTree(path, env["body"], true);
            // Changes were lost on the way: publish the whole subtree again.
            if (env["overflow"] | false) {
                c->get(path, [this, path](Status s, JsonVariantConst body) {
                    if (s == Status::Ok) publishTree(path, body, true);
                });
            }
        });
        tesser::Query q;
        q.interval = p.interval;
        std::string path = p.path;
        c->subscribe(
            path,
            [this, path](Status s, JsonVariantConst body) {
                if (s == Status::Ok) return publishTree(path, body, true);
                setError("publishing " + path + ": " + tesser::toString(s));
            },
            q);
        bridges_.push_back(std::move(b));
    }
}

void Mqtt::unbridge() { bridges_.clear(); }  // their subscriptions go with them

void Mqtt::publishTree(const std::string& path, JsonVariantConst v, bool retain) {
    if (v.is<JsonObjectConst>()) {
        for (JsonPairConst kv : v.as<JsonObjectConst>()) {
            std::string child = path;
            if (child.empty() || child.back() != '/') child += '/';
            child += kv.key().c_str();
            publishTree(child, kv.value(), retain);
        }
        return;
    }
    tesser::Reservation room = tesser::reserveBytes(kStateBytes);
    if (!room) {
        dropped_++;
        return;
    }
    std::string payload;
    serializeJson(v, payload);
    send(topic(path), std::move(payload), retain);
}

void Mqtt::send(std::string t, std::string payload, bool retain) {
    if (!client_ || !session_) return;
    if (client_->publish(std::move(t), std::move(payload), retain)) {
        published_++;
    } else {
        dropped_++;
    }
}

void Mqtt::command(const std::string& t, const std::string& payload) {
    std::string pre = topicPrefix() + "/";
    static constexpr size_t kSet = 4;  // "/set"
    if (t.size() <= pre.size() + kSet || t.compare(0, pre.size(), pre) != 0 ||
        t.compare(t.size() - kSet, kSet, "/set") != 0) {
        return;
    }
    // What follows is plain operator new in the device's task — rel, body,
    // the document, result, the closure's result — and the reply's document
    // and out are built the same way when the inbox delivers the reply; on
    // ESP-IDF without exceptions an exhausted heap aborts it. Their bytes
    // come from the byte budget first, as the publish and discovery paths
    // reserve theirs: short of them the command is dropped and counted,
    // rather than aborting the node (DESIGN 5.8). The prefix built for the
    // filter above is small and fixed, and counts here.
    size_t bytes = kCommandBytes + 3 * t.size() + 2 * payload.size();
    tesser::Reservation room = tesser::reserveBytes(bytes);
    if (!room) {
        dropped_++;
        return;
    }
    std::string rel = t.substr(pre.size(), t.size() - pre.size() - kSet);
    std::string body = payload;
    JsonDocument doc;
    if (payload.empty()) {
        body = "null";  // an action without argument
    } else if (tesser::parseJson(doc, payload)) {
        // Not JSON: plain text is a string ("ON", a name).
        doc.clear();
        doc.set(payload);
        body.clear();
        serializeJson(doc, body);
    }
    std::string result = pre + rel + "/result";
    // The room rides with the request: the reply is built when the inbox
    // delivers it, and the bytes go with the closure (a std::function
    // cannot hold a move-only Reservation, so it shares one).
    commander_->set("/" + rel, body,
                    [this, result, room = std::make_shared<tesser::Reservation>(std::move(room))](
                        Status s, JsonVariantConst b) {
                        JsonDocument r;
                        r["status"] = tesser::toString(s);
                        r["body"] = b;
                        std::string out;
                        serializeJson(r, out);
                        send(result, std::move(out), false);
                    });
}

void Mqtt::setError(const std::string& e) {
    if (e == error_) return;
    if (!e.empty()) tesser::logWarning("tesserkit: MQTT: %s", e.c_str());
    error_ = e;
    status_->changed();
}

}  // namespace tesserkit

namespace tesserkit {

#if defined(TESSERKIT_NO_HOME_ASSISTANT)

// Left out of the build (CONFIG_TESSERKIT_HOME_ASSISTANT=n).
void Mqtt::discover() {}
void Mqtt::announce() {}

#else

// Home Assistant discovery (docs/DESIGN.md section 5.8): a retained config
// per published value or action, under
// <discoveryPrefix>/<component>/<hostname>/<object id>/config.

const tesser::Node* Mqtt::resolve(const std::string& path, Access& write, const tesser::Node** parent) const {
    const tesser::Node* node = &dev_.api();
    write = node->writeAccess();
    *parent = nullptr;
    size_t start = !path.empty() && path[0] == '/' ? 1 : 0;
    while (start < path.size()) {
        size_t end = path.find('/', start);
        if (end == std::string::npos) end = path.size();
        if (node->type() != tesser::NodeType::Object) return nullptr;
        *parent = node;
        node = static_cast<const tesser::Object*>(node)->child(std::string_view(path).substr(start, end - start));
        if (!node) return nullptr;
        if (node->writeAccess() > write) write = node->writeAccess();
        start = end + 1;
    }
    return node;
}

void Mqtt::collect(const tesser::Node& n, const std::string& path, Access write,
                   std::vector<std::string>& out) const {
    if (out.size() >= kMaxEntities) return;
    if (n.type() == tesser::NodeType::Object) {
        if (hintOf(n, "hidden")) return;
        for (const tesser::Node* c = static_cast<const tesser::Object&>(n).first(); c; c = c->next()) {
            Access w = c->writeAccess() > write ? c->writeAccess() : write;
            collect(*c, path == "/" ? "/" + std::string(c->name()) : path + "/" + c->name(), w, out);
        }
        return;
    }
    if (componentOf(n, write <= Access::User)) out.push_back(path);
}

std::string Mqtt::discoveryTopic(const std::string& path, const tesser::Node& n, Access write) const {
    return discoveryPrefix_ + "/" + componentOf(n, write <= Access::User) + "/" + dev_.hostname() + "/" +
           objectId(path) + "/config";
}

// The station MAC in hex without separators: the discovery's unique_id and
// the device's identifier, the same across a rename (docs/DESIGN.md section
// 5.8). The topics keep the hostname: a rename moves the configs to the new
// name's topics and empties the old ones, and Home Assistant keeps the
// entities because their unique_ids do not change.
std::string Mqtt::discoveryMac() const {
    char s[13];
    for (int i = 0; i < 6; i++) snprintf(s + 2 * i, 3, "%02x", dev_.info().mac[i]);
    return s;
}

std::string Mqtt::discoveryConfig(const std::string& path, const tesser::Node& n, Access write,
                                  const tesser::Node* parent) const {
    bool writable = write <= Access::User;
    std::string component = componentOf(n, writable);
    writable = component != "sensor" && component != "binary_sensor";
    JsonDocument doc;
    std::string name = labelOf(n);
    if (parent && parent != &dev_.api()) name = std::string(labelOf(*parent)) + " " + name;
    doc["name"] = name;
    doc["unique_id"] = discoveryMac() + "_" + objectId(path);
    if (component != "button") doc["state_topic"] = topic(path);
    if (writable) doc["command_topic"] = topic(path) + "/set";
    doc["availability_topic"] = topicPrefix() + "/status";
    doc["payload_available"] = "online";
    doc["payload_not_available"] = "offline";
    if (startsWith(path, "/sys/")) doc["entity_category"] = writable ? "config" : "diagnostic";
    JsonObject device = doc["device"].to<JsonObject>();
    device["identifiers"].to<JsonArray>().add(discoveryMac());
    device["name"] = dev_.name();
    device["manufacturer"] = "TesserKIT";
    if (!dev_.info().chip.empty()) device["model"] = dev_.info().chip;
    if (!dev_.version().empty()) device["sw_version"] = dev_.version();
    if (uint32_t ip = dev_.address()) {
        char url[32];
        snprintf(url, sizeof(url), "http://%u.%u.%u.%u/", static_cast<unsigned>(ip >> 24),
                 static_cast<unsigned>((ip >> 16) & 0xFF), static_cast<unsigned>((ip >> 8) & 0xFF),
                 static_cast<unsigned>(ip & 0xFF));
        device["configuration_url"] = url;
    }
    if (component == "button") {
        doc["payload_press"] = "null";  // an action without argument
        std::string out;
        serializeJson(doc, out);
        return out;
    }
    const auto& v = static_cast<const tesser::ValueNode&>(n);
    const tesser::NodeMeta* meta = n.meta();
    bool numeric = v.kind() == tesser::ValueKind::Integer || v.kind() == tesser::ValueKind::Number;
    if (meta && meta->unit() && numeric) doc["unit_of_measurement"] = meta->unit();
    if (component == "switch" || component == "binary_sensor") {
        // Payloads are JSON: true and false.
        doc["payload_on"] = "true";
        doc["payload_off"] = "false";
        if (component == "switch") {
            doc["state_on"] = "true";
            doc["state_off"] = "false";
        }
    } else if (component == "number") {
        bool ranged = meta && meta->hasRange();
        doc["min"] = ranged ? meta->min() : -1e9;
        doc["max"] = ranged ? meta->max() : 1e9;
        float metaStep = meta ? meta->step() : 0;
        double step = metaStep > 0 ? static_cast<double>(metaStep) : v.kind() == tesser::ValueKind::Integer ? 1 : 0.001;
        doc["step"] = step;
        doc["mode"] = ranged ? "slider" : "box";
        if (v.kind() == tesser::ValueKind::Integer) doc["command_template"] = "{{ value | int }}";
    } else if (component == "sensor") {
        if (numeric) {
            doc["state_class"] = "measurement";
        } else {
            doc["value_template"] = "{{ value_json }}";
            if (const auto* opts = v.options()) {
                doc["device_class"] = "enum";
                JsonArray a = doc["options"].to<JsonArray>();
                for (const char* o : *opts) a.add(o);
            }
        }
    } else {  // select, text: JSON strings both ways
        doc["value_template"] = "{{ value_json }}";
        doc["command_template"] = "{{ value | tojson }}";
        if (const auto* opts = v.options()) {
            JsonArray a = doc["options"].to<JsonArray>();
            for (const char* o : *opts) a.add(o);
        } else if (v.maxLength() > 0 && v.maxLength() <= 255) {
            doc["max"] = static_cast<uint32_t>(v.maxLength());
        }
    }
    if (tesser::UiHint h = hintOf(n, "precision")) {
        if (h.kind == tesser::UiHint::Kind::Number) doc["suggested_display_precision"] = static_cast<int>(h.num);
    }
    std::string out;
    serializeJson(doc, out);
    return out;
}

void Mqtt::discover() {
    tesser::Reservation room = tesser::reserveBytes(kDiscoverBytes);
    discoverDue_ = !room;  // tick() comes back
    if (!room) return;
    std::vector<std::string> paths;
    if (homeAssistant_) {
        for (const MqttPublish& p : publish_) {
            if (p.path.empty()) continue;
            Access write;
            const tesser::Node* parent;
            const tesser::Node* n = resolve(p.path, write, &parent);
            std::string path = p.path.size() > 1 && p.path.back() == '/' ? p.path.substr(0, p.path.size() - 1) : p.path;
            if (n) collect(*n, path, write, paths);
        }
        std::sort(paths.begin(), paths.end());
        paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    }
    std::vector<std::string> topics;
    for (const std::string& path : paths) {
        Access write;
        const tesser::Node* parent;
        if (const tesser::Node* n = resolve(path, write, &parent)) topics.push_back(discoveryTopic(path, *n, write));
    }
    // What was announced and isn't any more: emptied, which removes it.
    for (const std::string& t : announced_) {
        if (std::find(topics.begin(), topics.end(), t) == topics.end() &&
            std::find(clearing_.begin(), clearing_.end(), t) == clearing_.end()) {
            clearing_.push_back(t);
        }
    }
    announced_ = topics;
    pending_ = paths;
    if (entities_ != topics.size()) {
        entities_ = static_cast<uint32_t>(topics.size());
        entitiesNode_->changed();
    }
}

void Mqtt::announce() {
    // A config at a time, while the client's queue takes them: discovery
    // never pushes the states out.
    for (int i = 0; i < kAnnouncePerTick && client_ && session_; i++) {
        if (!clearing_.empty()) {
            if (!client_->publish(clearing_.front(), std::string(), true)) return;
            published_++;
            clearing_.erase(clearing_.begin());
            continue;
        }
        if (pending_.empty()) return;
        tesser::Reservation room = tesser::reserveBytes(kConfigBytes, true);
        if (!room) return;  // it waits, as for the client's queue
        Access write;
        const tesser::Node* parent;
        const std::string& path = pending_.front();
        if (const tesser::Node* n = resolve(path, write, &parent)) {
            if (!client_->publish(discoveryTopic(path, *n, write), discoveryConfig(path, *n, write, parent), true)) return;
            published_++;
        }
        pending_.erase(pending_.begin());
    }
}

#endif

}  // namespace tesserkit
