// A Tunnel on lwIP: a netif of its own with no link layer, added and removed
// in the IP stack's task. Packets the stack routes to it are copied out to
// the Tunnel's owner; packets the owner hands in enter the stack as if they
// had arrived on it. After tsesp's firmware/main/tun.c (2026-12), which runs
// the same netif on a classic ESP32 and an S3.
#if defined(ESP_PLATFORM)

#include <stdlib.h>
#include <string.h>

#include "tesser/platform.h"
#include "tesserkit/platform.h"
#include "tesserkit/platform/esp/esp_internal.h"

#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"

namespace tesserkit {

namespace {

class EspTunnel : public Tunnel {
public:
    EspTunnel() {
        lock_ = xSemaphoreCreateMutex();
        instance_ = this;  // the one tunnel: init()/output() find it here
    }

    bool up(uint32_t ip, uint8_t prefix, uint16_t mtu, TunnelOutput out) override {
        if (!lock_ || prefix > 32 || mtu < 576) return false;
        xSemaphoreTake(lock_, portMAX_DELAY);
        takeDown();
        bool ok = false;
        buf_ = static_cast<uint8_t*>(malloc(mtu));
        if (buf_) {
            ip_ = ip;
            prefix_ = prefix;
            mtu_ = mtu;
            out_ = std::move(out);
            ok = esp_netif_tcpip_exec(add, this) == ESP_OK;
            if (!ok) {
                out_ = nullptr;
                free(buf_);
                buf_ = nullptr;
            }
        }
        up_ = ok;
        xSemaphoreGive(lock_);
        if (!ok) tesser::logError("tesserkit: the tunnel's interface couldn't be added");
        return ok;
    }

    void down() override {
        if (!lock_) return;
        xSemaphoreTake(lock_, portMAX_DELAY);
        takeDown();
        xSemaphoreGive(lock_);
    }

    bool input(const uint8_t* packet, size_t len) override {
        if (!lock_ || len == 0 || len > 0xFFFF) return false;
        xSemaphoreTake(lock_, portMAX_DELAY);
        bool ok = false;
        if (up_ && len <= mtu_) {
            // PBUF_LINK, not PBUF_RAW: a packet the stack forwards gets a
            // link header put in front, and one without room for it is
            // dropped without a word (tsesp's tun.c found this).
            pbuf* p = pbuf_alloc(PBUF_LINK, static_cast<u16_t>(len), PBUF_RAM);
            if (p) {
                pbuf_take(p, packet, static_cast<u16_t>(len));
                // tcpip_input(): queued for the IP stack's task.
                ok = netif_.input(p, &netif_) == ERR_OK;
                if (!ok) pbuf_free(p);
            }
        }
        xSemaphoreGive(lock_);
        return ok;
    }

private:
    // Under lock_.
    void takeDown() {
        if (!up_) return;
        esp_netif_tcpip_exec(remove, this);
        // The IP stack's task no longer calls output(): out_ and buf_ can go.
        up_ = false;
        out_ = nullptr;
        free(buf_);
        buf_ = nullptr;
    }

    // In the IP stack's task.
    static esp_err_t add(void* arg) {
        auto* self = static_cast<EspTunnel*>(arg);
        ip4_addr_t ip, mask, gw;
        ip.addr = esp::toNetwork(self->ip_);
        mask.addr = esp::toNetwork(self->prefix_ ? 0xFFFFFFFFu << (32 - self->prefix_) : 0);
        gw.addr = 0;
        memset(&self->netif_, 0, sizeof(self->netif_));
        // The state is NULL, as in tsesp's tun.c: ESP-IDF's global netif
        // ext-status callback reads netif->state as an esp_netif_t* (its
        // DHCP callback then dereferences the EspTunnel as if it were one
        // and panics in netif_set_addr, on the first boot that gets an
        // address). init()/output() reach the instance through instance_.
        if (!netif_add(&self->netif_, &ip, &mask, &gw, nullptr, init, tcpip_input)) return ESP_FAIL;
        // Never netif_set_default(): the default route stays Network's.
        netif_set_link_up(&self->netif_);
        netif_set_up(&self->netif_);
        return ESP_OK;
    }

    static esp_err_t remove(void* arg) {
        auto* self = static_cast<EspTunnel*>(arg);
        netif_set_down(&self->netif_);
        netif_remove(&self->netif_);
        return ESP_OK;
    }

    static err_t init(struct netif* n) {
        auto* self = instance_;
        if (!self) return ERR_ARG;
        n->name[0] = 't';
        n->name[1] = 'n';
        n->output = output;
        n->mtu = self->mtu_;
        n->hwaddr_len = 0;
        // No NETIF_FLAG_ETHARP or BROADCAST: tcpip_input() then hands packets
        // to ip_input(), and nothing broadcasts on it.
        n->flags = 0;
        return ERR_OK;
    }

    static err_t output(struct netif* n, struct pbuf* p, const ip4_addr_t*) {
        auto* self = instance_;
        if (!self || !self->out_ || p->tot_len > self->mtu_) return ERR_IF;
        u16_t len = pbuf_copy_partial(p, self->buf_, p->tot_len, 0);
        self->out_(self->buf_, len);
        return ERR_OK;
    }

    static EspTunnel* instance_;  // the one tunnel, for init()/output()
    SemaphoreHandle_t lock_ = nullptr;
    struct netif netif_ = {};
    bool up_ = false;
    uint32_t ip_ = 0;
    uint8_t prefix_ = 0;
    uint16_t mtu_ = 0;
    uint8_t* buf_ = nullptr;  // output()'s copy: one packet at a time, in the IP stack's task
    TunnelOutput out_;
};

EspTunnel* EspTunnel::instance_ = nullptr;

}  // namespace

Tunnel* espTunnel() {
    static EspTunnel tunnel;
    return &tunnel;
}

}  // namespace tesserkit

#endif
