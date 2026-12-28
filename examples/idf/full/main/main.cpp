// Every TesserKIT service and transport in one firmware, with ESP-IDF, and
// the factory defaults each one takes. A starting point to strip down: the
// minimal example is the other end.
//
// Reach it from the launcher (https://leokeba.github.io/TesserKIT/): over USB,
// Bluetooth, the network or the bridge; from its own page; over MQTT and
// Art-Net; and from the nodes nearby over ESP-NOW and the nodes on the LAN over
// UDP, which it shows under Nodes nearby (a UI host). Two boards running it
// show each other, and /sys/udp/send writes to every one of them at once.
//
// A gitignored main/secrets.h may define:
//   WIFI_SSID, WIFI_PASSWORD  the factory default network
//   WIFI_TX_POWER             dBm, for boards with a weak supply
//   MQTT_URI                  a broker, enabled from the start
//   ADMIN_PASSWORD            an "admin" account from the start (else the
//                             device is open until one is added)
//   NOWTP_PAIRING_CODE        what pairings between nodes must know
//   TS_AUTH_KEY               a Tailscale auth key, enabled from the start
//                             (with -DTAILSCALE=y)
//
// What it runs is in Kconfig (main/Kconfig.projbuild, idf.py menuconfig), so a
// profile is a configuration file: -DPROFILE=classic leaves Bluetooth out, for
// a classic ESP32 without PSRAM (profiles/, DESIGN.md 11). The board's options
// also come as -D, written into the build's defaults (../CMakeLists.txt):
// -DBATTERY_GPIO=n adds the Battery service on that ADC pin, through a divider
// of two equal resistors; -DETHERNET_BOARD=gledopto uses that board's
// Ethernet; -DETHERNET_W5500="sck,miso,mosi,cs,irq" a W5500 module on those
// GPIOs; -DLED_GPIO=n the LED's pin; -DBUTTON_GPIO=n and -DSTATUS_LED_GPIO=n
// the Board service's button and status LED.
#include <algorithm>
#include <vector>

#include "TesserKIT.h"
#include "driver/ledc.h"
#include "esp_idf_version.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#if CONFIG_FULL_TAILSCALE_PROBE && CONFIG_FULL_TAILSCALE
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#endif

#if defined(SOC_USB_SERIAL_JTAG_SUPPORTED) && ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 3, 0)
#define FULL_HAVE_USB_SERIAL_JTAG 1
#else
#define FULL_HAVE_USB_SERIAL_JTAG 0
#endif

#if __has_include("secrets.h")
#include "secrets.h"
#endif

namespace {

// The LED: CONFIG_FULL_LED_GPIO, by default GPIO 2, the blue LED of most
// ESP32 devkits, dimmed with PWM. Each write applies at once, whoever makes it
// (the interface, a timer, Art-Net, MQTT, a node nearby, the settings
// restored at boot).
constexpr int kLedGpio = CONFIG_FULL_LED_GPIO;

// The release asset this build updates from: tesserkit-<profile>-<target>.bin,
// with the Ethernet board after the profile (tesserkit-classic-gledopto-esp32.bin),
// so a board never installs an image without its Ethernet.
#if defined(CONFIG_FULL_ETHERNET_NONE)
#define RELEASE_BOARD ""
#else
#define RELEASE_BOARD "-" CONFIG_FULL_ETHERNET_BOARD
#endif

struct Led {
    bool on = false;
    int brightness = 128;

    void begin() {
        ledc_timer_config_t timer = {};
        timer.speed_mode = LEDC_LOW_SPEED_MODE;
        timer.duty_resolution = LEDC_TIMER_8_BIT;
        timer.timer_num = LEDC_TIMER_0;
        timer.freq_hz = 5000;
        timer.clk_cfg = LEDC_AUTO_CLK;
        ledc_timer_config(&timer);
        ledc_channel_config_t channel = {};
        channel.gpio_num = kLedGpio;
        channel.speed_mode = LEDC_LOW_SPEED_MODE;
        channel.channel = LEDC_CHANNEL_0;
        channel.timer_sel = LEDC_TIMER_0;
        ledc_channel_config(&channel);
        apply();
    }
    void apply() const {
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, on ? static_cast<uint32_t>(brightness) : 0);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    }
};

void describe(tesser::Object& o, Led& led) {
    o.value("on", [&led] { return led.on; }, [&led](bool on) { led.on = on; led.apply(); }).persist();
    o.value("brightness", [&led] { return led.brightness; }, [&led](int b) { led.brightness = b; led.apply(); })
        .range(0, 255)
        .step(5)
        .persist();
}

Led led;

#if CONFIG_FULL_DMX_PROBE > 0 && CONFIG_FULL_ARTNET && CONFIG_FULL_SACN
// A load test's sink (test/e2e_dmx.py): what an LED controller does with each
// frame, a copy into its frame buffer under a spinlock, then counted.
struct DmxProbe : tesserkit::DmxSink {
    static constexpr int kUniverses = CONFIG_FULL_DMX_PROBE;
    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    uint8_t buffer[kUniverses][512] = {};
    uint32_t frames[kUniverses] = {};
    uint32_t artnet = 0, sacn = 0, syncs = 0, longestUs = 0;

    void frame(const tesserkit::DmxFrame& f) override {
        int64_t start = esp_timer_get_time();
        bool art = f.protocol == tesserkit::DmxProtocol::ArtNet;
        int i = art ? f.universe : f.universe - 1;  // Art-Net 0 to n-1, sACN 1 to n
        if (i < 0 || i >= kUniverses) return;
        portENTER_CRITICAL(&mux);
        memcpy(buffer[i], f.data, f.length);
        frames[i]++;
        (art ? artnet : sacn)++;
        portEXIT_CRITICAL(&mux);
        uint32_t us = static_cast<uint32_t>(esp_timer_get_time() - start);
        if (us > longestUs) longestUs = us;
    }
    void sync(const tesserkit::DmxSync&) override { syncs++; }

    void describe(tesser::Object& o) {
        o.label("DMX probe").doc("Frames handed to the application's sink (test/e2e_dmx.py)");
        o.value("universes", kUniverses);
        o.value("artnet", [this] { return artnet; }).watch();
        o.value("sacn", [this] { return sacn; }).watch();
        o.value("syncs", [this] { return syncs; }).watch();
        o.value("least", [this] { return *std::min_element(frames, frames + kUniverses); })
            .doc("The frames of the universe with fewest");
        o.value("most", [this] { return *std::max_element(frames, frames + kUniverses); });
        o.value("longestUs", [this] { return longestUs; }).unit("µs").doc("The longest frame() call");
        o.action("reset", [this] {
            portENTER_CRITICAL(&mux);
            memset(frames, 0, sizeof(frames));
            artnet = sacn = syncs = longestUs = 0;
            portEXIT_CRITICAL(&mux);
        });
    }
};
DmxProbe probe;
#endif

#if CONFIG_FULL_TAILSCALE_PROBE && CONFIG_FULL_TAILSCALE
// A perf test's instrument (test/perf_tailscale.py): zeros on port 5001 to
// whoever connects, until they close. The buffer is static, so the task's
// stack stays small; the card asks for priority 5.
void tailscaleProbeTask(void*) {
    static char zeros[4096] = {};
    for (;;) {
        int listener = socket(AF_INET, SOCK_STREAM, 0);
        if (listener < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(5001);
        addr.sin_addr.s_addr = INADDR_ANY;
        if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listener, 1) != 0) {
            close(listener);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        for (;;) {
            int conn = accept(listener, nullptr, nullptr);
            if (conn < 0) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            while (send(conn, zeros, sizeof(zeros), 0) > 0) {
            }
            close(conn);
        }
    }
}
#endif

tesserkit::Device dev("TesserKIT");
tesserkit::System sys(dev);           // /sys/status, restart, factory reset, core dump
tesserkit::Network net(dev);          // Wi-Fi, Ethernet, access point, captive portal, mDNS
tesserkit::Time timekeeper(dev);      // SNTP, time zone
tesserkit::Firmware firmware(dev);    // upload, URL, GitHub releases, rollback
tesserkit::Files files(dev);          // LittleFS: stored backups, the application's files
tesserkit::Backup backup(dev);        // the settings as a file, and stored on the device
#if CONFIG_FULL_TIMERS
tesserkit::Timers timers(dev);        // daily schedules
#endif
#if CONFIG_FULL_AUTH
tesserkit::Auth auth(dev);            // accounts and sign-in
#endif
#if CONFIG_FULL_MQTT
tesserkit::Mqtt mqtt(dev);            // a broker bridge
#endif
#if CONFIG_FULL_TAILSCALE
tesserkit::Tailscale tailscale(dev);  // the device in a tailnet
#endif
#if CONFIG_FULL_ARTNET
tesserkit::ArtNet artnet(dev);        // lighting consoles
#endif
#if CONFIG_FULL_SACN
tesserkit::Sacn sacn(dev);            // lighting consoles over E1.31
#endif
#if CONFIG_FULL_BLUETOOTH  // not on the ESP32-C3 (sdkconfig.defaults.esp32c3), nor in the classic profile
tesserkit::Bluetooth bluetooth(dev);  // the launcher from a phone
#endif
#if CONFIG_FULL_NOWTP
tesserkit::NowTp espNow(dev);         // the nodes nearby over ESP-NOW (after Network: Wi-Fi first)
#endif
#if CONFIG_FULL_UDP
tesserkit::UdpApi udp(dev);           // the nodes on the LAN over UDP, and writes to all at once
#endif
#if CONFIG_FULL_PEERS
tesserkit::Peers peers(dev);          // how the nodes are reached: UDP, NowTP, in which order
#endif
#if CONFIG_FULL_CLOCK && CONFIG_FULL_UDP
tesserkit::NetworkClock netClock(dev, &udp);  // /sys/clock: one time over UDP and NowTP, timed writes
#elif CONFIG_FULL_CLOCK
tesserkit::NetworkClock netClock(dev, nullptr);
#endif
#if CONFIG_FULL_TIMELINE
tesserkit::Timeline part(dev, "part");  // /part: a file of timed writes, played on network time
#endif
#if CONFIG_FULL_SEQUENCER
tesserkit::Sequencer sequencer(dev);  // /sequencer: steps played in turn
#endif
#if CONFIG_FULL_LOG
tesserkit::Log logs(dev);             // the firmware's log, as events and a file
#endif
#if CONFIG_FULL_SLEEP
tesserkit::Sleep sleeper(dev, &net);  // deep sleep, woken by a timer or the BOOT button
#endif
#if CONFIG_FULL_BATTERY_GPIO >= 0
tesserkit::Battery battery(dev);      // charge and voltage
#endif
#if CONFIG_FULL_BOARD
tesserkit::Board board(dev, &net);    // the status LED and the function button
#endif
// The launcher's USB way: envelopes on the console's UART, Admin (physical
// access). Logs stay at warnings (sdkconfig.defaults).
tesser::UartTransport serialApi(dev.api(), UART_NUM_0);
#if FULL_HAVE_USB_SERIAL_JTAG
// The same, on the chip's own USB-Serial-JTAG port (S3, C3): nothing is
// wired to UART0 on those boards, so this is the way in over USB.
tesser::UsbSerialJtagTransport usbApi(dev.api());
#endif

}  // namespace

extern "C" void app_main() {
#if CRASH_AT_BOOT
    // A broken update: the bootloader must go back to the previous image.
    vTaskDelay(pdMS_TO_TICKS(2000));
    *static_cast<volatile int*>(nullptr) = 1;
#endif
    // Factory defaults: what a new device, or one reset, starts with.
#if defined(WIFI_SSID) && defined(WIFI_PASSWORD)
    net.defaultNetwork(WIFI_SSID, WIFI_PASSWORD);
#endif
#if defined(WIFI_TX_POWER)
    net.txPower(WIFI_TX_POWER);
#endif
    // Ethernet, preferred while it has an address.
#if CONFIG_FULL_ETHERNET_GLEDOPTO
    net.ethernet(tesserkit::boards::gledopto());
#elif CONFIG_FULL_ETHERNET_WT32_ETH01
    net.ethernet(tesserkit::boards::wt32Eth01());
#elif CONFIG_FULL_ETHERNET_OLIMEX_ESP32_POE
    net.ethernet(tesserkit::boards::olimexEsp32Poe());
#elif CONFIG_FULL_ETHERNET_ESP32_ETHERNET_KIT
    net.ethernet(tesserkit::boards::esp32EthernetKit());
#elif CONFIG_FULL_ETHERNET_W5500
    net.ethernet(tesserkit::boards::w5500(CONFIG_FULL_W5500_SCK, CONFIG_FULL_W5500_MISO, CONFIG_FULL_W5500_MOSI,
                                          CONFIG_FULL_W5500_CS, CONFIG_FULL_W5500_IRQ, CONFIG_FULL_W5500_RESET));
#endif
    net.apMode(tesserkit::ApMode::Fallback);  // its own network while no other is joined
    timekeeper.defaultTz("CET-1CEST,M3.5.0,M10.5.0/3").defaultServer("pool.ntp.org");
    // Updates from this repository's releases, and from any URL.
    firmware.github("leokeba/TesserKIT", "tesserkit-" CONFIG_FULL_PROFILE RELEASE_BOARD "-{target}.bin");
#if CONFIG_FULL_NOWTP || CONFIG_FULL_UDP
    firmware.peerUpdates();  // this image to the nodes nearby that run the same build
#endif
#if CONFIG_FULL_AUTH && defined(ADMIN_PASSWORD)
    auth.defaultAdmin("admin", ADMIN_PASSWORD);
#endif
#if CONFIG_FULL_TIMERS
    tesserkit::Timer evening;  // the LED on at dusk on weekdays
    snprintf(evening.name, sizeof(evening.name), "%s", "evening");
    snprintf(evening.time, sizeof(evening.time), "%s", "19:30");
    evening.days = 0x1F;
    evening.path = "/led/on";
    evening.value = "true";
    timers.add(evening);
#endif
#if CONFIG_FULL_SEQUENCER
    // A blink: on and off every half second, until stopped (off then).
    for (bool lit : {true, false}) {
        tesserkit::Step s;
        snprintf(s.name, sizeof(s.name), "%s", lit ? "on" : "off");
        s.path = "/led/on";
        s.value = lit ? "true" : "false";
        s.wait = tesserkit::Wait::Time;
        s.ms = 500;
        s.next = lit ? "+1" : "on";
        sequencer.add(s);
    }
    sequencer.finally("/led/on", "false");
#endif
    // Writes to every node nearby (/peers/*/...) each wait in a pending slot.
    dev.api().config().maxPending = 8;
#if CONFIG_FULL_MQTT
    mqtt.tls().publish("/led", 0).publish("/sys/status", 10000).homeAssistant(true);
#if defined(MQTT_URI)
    mqtt.broker(MQTT_URI).enable(true);
#endif
#endif
#if CONFIG_FULL_TAILSCALE && defined(TS_AUTH_KEY)
    tailscale.authKey(TS_AUTH_KEY).enable(true);
#endif
#if CONFIG_FULL_ARTNET
    // Universe 0: channel 1 dims the LED, channel 2 above half switches it on.
    tesserkit::ArtNetMapping brightness;
    brightness.path = "/led/brightness";
    brightness.coarse = 1;
    brightness.max = 255;
    tesserkit::ArtNetMapping on;
    on.path = "/led/on";
    on.coarse = 2;
    on.threshold = 128;
    artnet.universe(0).map(brightness).map(on);
#endif
#if CONFIG_FULL_SACN
    sacn.universe(1);  // no mappings: the console's universe 1 is free to the application
#endif
#if CONFIG_FULL_DMX_PROBE > 0 && CONFIG_FULL_ARTNET && CONFIG_FULL_SACN
    std::vector<uint16_t> universes;
    for (int u = 0; u < DmxProbe::kUniverses; u++) universes.push_back(static_cast<uint16_t>(u));
    artnet.sink(&probe).universes(universes);
    for (uint16_t& u : universes) u++;
    sacn.sink(&probe).universes(universes);
#endif
#if CONFIG_FULL_NOWTP && defined(NOWTP_PAIRING_CODE)
    espNow.pairingCode(NOWTP_PAIRING_CODE);
#endif
#if CONFIG_FULL_SLEEP
    // The BOOT button, low when pressed. On most Ethernet boards GPIO 0 is
    // the RMII clock input instead, which would wake the chip at once.
    if (!net.ethernetBoard() || !net.ethernetBoard()->uses(0)) sleeper.wakePin(0);
#endif
#if CONFIG_FULL_BATTERY_GPIO >= 0
    battery.adc(CONFIG_FULL_BATTERY_GPIO, 2.0f);
#endif
#if CONFIG_FULL_BOARD
    // A short press opens (or closes) the access point for 10 minutes, held
    // 3 s restarts, 10 s resets.
    board.button(CONFIG_FULL_BUTTON_GPIO).led(CONFIG_FULL_STATUS_LED_GPIO);
#endif

    // The application: the LED, and a dashboard over it and the nodes nearby
    // ("$" stands for each node under /peers).
    led.begin();
#if CONFIG_FULL_SLEEP
    dev.onSleep([] {
        led.on = false;  // dark while asleep
        led.apply();
    });
#endif
    dev.api().mount("led", led).label("LED").ui("icon", "bulb");
#if CONFIG_FULL_DMX_PROBE > 0 && CONFIG_FULL_ARTNET && CONFIG_FULL_SACN
    probe.describe(dev.api().object("dmx"));
#endif
    static tesserui::Views views(dev.api());
    auto& home = views.page("overview", "Overview").icon("home");
    home.card("LED").node("/led");
    home.card("Device").node("/sys/status/state").node("/sys/status/heap").node("/sys/network/wifi/status/rssi");
#if CONFIG_FULL_NOWTP || CONFIG_FULL_UDP
    home.card("Nodes nearby").each("/peers", "$/led");
#endif

    dev.cors("https://leokeba.github.io");  // the launcher, reaching the device by its address
    // Hold console log output out of a streaming serial reply before
#if CONFIG_FULL_PEERS && CONFIG_FULL_TIMELINE
    // A part another node started stops when that node is gone for good
    // (/sys/peers/grace); an application's own nodes, tracked with
    // api.trackWriter(), are released by the same call.
    peers.onDeviceLost([](const tesser::PeerAddress& device, tesser::PeerLoss reason) {
        dev.api().writerLost(device, reason);
    });
#endif
    // dev.begin(): the Log service installs its own vprintf hook there,
    // and it chains to this one, so /sys/log keeps capturing lines.
    // (serialApi.begin() alone would leave that hook alone.)
    serialApi.holdLogs();
#if FULL_HAVE_USB_SERIAL_JTAG
    usbApi.holdLogs();
#endif
    dev.begin();
    serialApi.begin();
#if FULL_HAVE_USB_SERIAL_JTAG
    usbApi.begin();
#endif
#if CONFIG_FULL_TAILSCALE_PROBE && CONFIG_FULL_TAILSCALE
    xTaskCreate(tailscaleProbeTask, "tsprobe", 4096, nullptr, 5, nullptr);
#endif
}

// The services above are globals, so the compiler would register each one's
// destructor with __cxa_atexit. Nothing on the chip ever exits, so those
// registrations do nothing: they only keep the destructors linked and
// picolibc's 384 B on_exits table in .dram0.bss. With main in LTO the
// compiler sees this stub is a no-op and drops the registrations (2,000 B
// of flash and 384 B of RAM on full/ESP32); an application with global
// services can define the same stub at the end of its own main.
extern "C" int __cxa_atexit(void (*destructor)(void*), void* arg, void*) noexcept {
    (void)destructor;
    (void)arg;
    return 0;
}
