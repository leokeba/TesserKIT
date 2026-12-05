// The lwIP transport of TesserKIT's light mDNS responder (MdnsLight): one UDP
// socket per interface -- the station, Ethernet and the access point -- each
// bound to 5353 on its own netif through SO_BINDTODEVICE, polled from the
// device's task. lwIP demuxes by the receiving netif (udp_input_local_match
// checks pcb->netif_idx first), so a datagram reaches only the socket of the
// interface it came in on, and recvfrom names that one; nothing crosses into
// lwIP's threads (docs/DESIGN.md section 5.2). Compiled in with
// TESSERKIT_MDNS_LIGHT only.
#if defined(ESP_PLATFORM) && defined(TESSERKIT_MDNS_LIGHT)

#include "tesser/platform.h"
#include "tesserkit/mdns_light.h"
#include "tesserkit/platform.h"
#include "tesserkit/platform/esp/esp_internal.h"

#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "lwip/igmp.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"

namespace tesserkit {

namespace {

constexpr uint32_t kGroup = 0xE00000FB;  // 224.0.0.251, a.b.c.d as (a << 24) | ...

esp_netif_t* handle(NetIf n) {
    return esp_netif_get_handle_from_ifkey(n == NetIf::Station ? "WIFI_STA_DEF" : n == NetIf::Ethernet ? "ETH_DEF" : "WIFI_AP_DEF");
}

// A join or leave, run in lwIP's task.
struct GroupCall {
    size_t which;
    bool join;
};

// In lwIP's task: the responder's group on one interface.
esp_err_t applyGroup(void* arg) {
    const GroupCall& c = *static_cast<const GroupCall*>(arg);
    netif* nif = nullptr;
    if (esp_netif_t* h = handle(static_cast<NetIf>(c.which))) nif = static_cast<netif*>(esp_netif_get_netif_impl(h));
    if (!nif || !(nif->flags & NETIF_FLAG_IGMP)) return ESP_OK;
    ip4_addr_t a;
    a.addr = esp::toNetwork(kGroup);
    // Without the interface's MAC filter: while a UdpSocket's groups put
    // Ethernet in all-multicast, its seven filters would only log failures
    // (udp_groups_esp.cpp).
    netif_igmp_mac_filter_fn filter = nif->igmp_mac_filter;
    nif->igmp_mac_filter = nullptr;
    if (c.join) {
        if (!igmp_lookfor_group(nif, &a)) igmp_joingroup_netif(nif, &a);
    } else if (igmp_lookfor_group(nif, &a)) {
        igmp_leavegroup_netif(nif, &a);
    }
    nif->igmp_mac_filter = filter;
    return ESP_OK;
}

class EspMdnsSocket : public MdnsSocket {
public:
    bool send(NetIf n, uint32_t ip, uint16_t port, const uint8_t* data, size_t len) override {
        int fd = socketOf(n);
        if (fd < 0) return false;
        sockaddr_in to = {};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        to.sin_addr.s_addr = esp::toNetwork(ip);
        return sendto(fd, data, len, 0, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == static_cast<int>(len);
    }

    size_t receive(NetIf& n, uint8_t* buf, size_t cap, uint32_t& fromIp, uint16_t& fromPort) override {
        // The sockets and the group follow each interface's address: created
        // on its first tick up, joined then, left when it goes down.
        for (size_t i = 0; i < 3; ++i) {
            const bool up = hasAddress(i);
            if (up && fds_[i] < 0) socketOf(static_cast<NetIf>(i));
            if (joined_[i] != up) syncGroup(i, up);
        }
        // The first socket with a datagram names the interface: lwIP gave it
        // to the bound netif only.
        for (size_t i = 0; i < 3; ++i) {
            if (fds_[i] < 0) continue;
            sockaddr_in from = {};
            socklen_t len = sizeof(from);
            int got = recvfrom(fds_[i], buf, cap, MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&from), &len);
            if (got <= 0) continue;
            n = static_cast<NetIf>(i);
            fromIp = esp::fromNetwork(from.sin_addr.s_addr);
            fromPort = ntohs(from.sin_port);
            return static_cast<size_t>(got);
        }
        return 0;
    }

private:
    // One socket per interface, made on first use. SO_BINDTODEVICE before the
    // bind (TesserAPI's idiom): lwIP routes sends out the bound netif and
    // delivers receives to it alone. Kept while the responder is off too:
    // TesserKIT never deletes its netifs, so the binding stays valid.
    int socketOf(NetIf n) {
        int& fd = fds_[static_cast<size_t>(n)];
        if (fd >= 0) return fd;
        esp_netif_t* netif = handle(n);
        if (!netif) return -1;
        struct ifreq ifr = {};
        if (esp_netif_get_netif_impl_name(netif, ifr.ifr_name) != ESP_OK) return -1;
        fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd < 0) {
            logOnce(n);
            return -1;
        }
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr)) != 0) {
            close(fd);
            fd = -1;
            logOnce(n);
            return -1;
        }
        sockaddr_in any = {};
        any.sin_family = AF_INET;
        any.sin_port = htons(5353);
        any.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(fd, reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0) {
            close(fd);
            fd = -1;
            logOnce(n);
            return -1;
        }
        return fd;
    }

    bool hasAddress(size_t i) const {
        esp_netif_t* netif = handle(static_cast<NetIf>(i));
        if (!netif) return false;
        esp_netif_ip_info_t info;
        return esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0;
    }

    void syncGroup(size_t i, bool join) {
        joined_[i] = join;
        GroupCall c{which: i, join: join};
        esp_netif_tcpip_exec(applyGroup, &c);
    }

    // Once per interface: the socket is retried on every tick meanwhile.
    void logOnce(NetIf n) {
        if (logged_[static_cast<size_t>(n)]) return;
        logged_[static_cast<size_t>(n)] = true;
        tesser::logError("tesserkit: mDNS light: no socket on interface %d", static_cast<int>(n));
    }

    int fds_[3] = {-1, -1, -1};
    bool joined_[3] = {false, false, false};
    bool logged_[3] = {false, false, false};
};

}  // namespace

Mdns* espMdnsLight() {
    static EspMdnsSocket socket;
    static MdnsLight light(&socket);
    return &light;
}

}  // namespace tesserkit

#endif
