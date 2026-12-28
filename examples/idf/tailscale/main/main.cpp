// A TesserKIT device in a tailnet, on an ESP32 without PSRAM: its page and
// API are reachable from anywhere your Tailscale devices are, with no port
// opened on the router. A small set of services, so Tailscale fits
// (docs/DESIGN.md section 5.28); examples/idf/full with -DPROFILE=psram
// -DTAILSCALE=y has them all, on an ESP32-S3 with PSRAM.
//
// To join a tailnet, once the device is on your Wi-Fi (join its
// "tesserkit-tailscale-xxxx" network from a phone to add it):
//  - open its page, Settings, Tailscale, and turn it on: a login link
//    appears, which adds the device to the account you sign in with; or
//  - paste an auth key there first (Tailscale's admin console, Settings,
//    Keys): no login. A tagged key is best: the device's own key then
//    doesn't expire; or
//  - build the key in: TS_AUTH_KEY in main/secrets.h.
//
// Give several devices the same group (Settings, Nodes, or GROUP below) and
// each shows the others under "Nodes nearby", on the same network or through
// the tailnet.
//
// A gitignored main/secrets.h may define TS_AUTH_KEY, GROUP, WIFI_SSID and
// WIFI_PASSWORD (the factory default network), and WIFI_TX_POWER (dBm) for
// boards with a weak supply. An image with a key in it lets whoever has the
// file into the tailnet: don't publish it.
#include "TesserKIT.h"

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#include "driver/gpio.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

namespace {

struct Led {
    bool on = false;
    void begin() {
        gpio_reset_pin(kPin);
        gpio_set_direction(kPin, GPIO_MODE_OUTPUT);
        apply();
    }
    void apply() const { gpio_set_level(kPin, on); }
    static constexpr gpio_num_t kPin = static_cast<gpio_num_t>(CONFIG_TAILSCALE_LED_GPIO);
};

void describe(tesser::Object& o, Led& led) {
    o.value("on", [&led] { return led.on; }, [&led](bool on) { led.on = on; led.apply(); }).persist();
}

Led led;

tesserkit::Device dev("TesserKIT Tailscale");
tesserkit::System sys(dev);
tesserkit::Network net(dev);
tesserkit::Time timekeeper(dev);      // WireGuard needs the time
tesserkit::Firmware firmware(dev);    // updates by upload, through the tailnet too
tesserkit::Backup backup(dev);
tesserkit::Auth auth(dev);            // open until an admin account exists
tesserkit::Tailscale tailscale(dev);
tesserkit::UdpApi udp(dev);           // the other nodes, on the network and in the tailnet
tesserkit::Peers peers(dev);          // the group
// The launcher's USB way: envelopes on the console's port, Admin.
tesser::UartTransport serialApi(dev.api(), UART_NUM_0);
#if SOC_USB_SERIAL_JTAG_SUPPORTED
tesser::UsbSerialJtagTransport usbApi(dev.api());
#endif

}  // namespace

extern "C" void app_main() {
#if defined(WIFI_SSID) && defined(WIFI_PASSWORD)
    net.defaultNetwork(WIFI_SSID, WIFI_PASSWORD);
#endif
#if defined(WIFI_TX_POWER)
    net.txPower(WIFI_TX_POWER);
#endif
#if defined(GROUP)
    peers.group(GROUP);
#endif
#if defined(TS_AUTH_KEY)
    tailscale.authKey(TS_AUTH_KEY).enable(true);
#endif
    // No firmware.github() here: without PSRAM, a second TLS session doesn't
    // fit beside the relay's (DESIGN.md section 5.28).
    led.begin();
    dev.api().mount("led", led).label("LED").ui("icon", "bulb");
    dev.cors("https://leokeba.github.io");  // the launcher, reaching the device by its address
    dev.begin();
    serialApi.begin();
#if SOC_USB_SERIAL_JTAG_SUPPORTED
    usbApi.begin();
#endif
}
