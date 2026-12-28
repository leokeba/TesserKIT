// TesserAPI's UdpTransport: the API over UDP on the LAN.
#if defined(ESP_PLATFORM)

#include <memory>

#include "tesser/transports/udp_transport.h"
#include "tesser/udp_link.h"
#include "tesserkit/platform.h"

namespace tesserkit {

namespace {

class EspUdpApi : public UdpApiTransport {
public:
    bool begin(tesser::Api& api, uint16_t port, const std::string& name, size_t maxCalls, bool ownTask,
               std::function<void()> queued, uint8_t interfaces) override {
        if (!transport_) {
            tesser::DatagramEndpoint::Options o = tesser::UdpLink::endpointOptions();
            o.maxCalls = maxCalls;
            transport_.reset(new tesser::UdpTransport(&api, tesser::UdpLink::Options(), o));
        }
        if (side_) transport_->link().onSide(side_);
        port_ = port;
        applyTunnel();
        transport_->setName(name);
        transport_->setInterfaces(interfaces);
        polled_ = !ownTask;
        if (polled_) transport_->link().onQueued(std::move(queued));
        return transport_->begin(port, polled_ ? tesser::UdpTransport::Tasks::Receive : tesser::UdpTransport::Tasks::Both);
    }
    void poll() override {
        if (polled_ && transport_) transport_->poll();
    }
    void end() override {
        if (transport_) transport_->end();
    }
    tesser::UdpLink* link() override { return transport_ ? &transport_->link() : nullptr; }
    void onSide(SideFn fn) override { side_ = std::move(fn); }
    void tunnel(uint32_t ip, uint8_t prefix, uint16_t mtu, const std::vector<uint32_t>& seek,
                size_t atOnce) override {
        tunnelIp_ = ip;
        tunnelPrefix_ = prefix;
        tunnelMtu_ = mtu;
        seek_ = seek;
        atOnce_ = atOnce;
        applyTunnel();
    }

private:
    void applyTunnel() {
        if (!transport_) return;
        transport_->link().setTunnel(tunnelIp_, tunnelPrefix_, tunnelMtu_);
        std::vector<tesser::PeerAddress> at;
        at.reserve(seek_.size());
        for (uint32_t a : seek_) {
            at.push_back(tesser::udpAddress(static_cast<uint8_t>(a >> 24), static_cast<uint8_t>(a >> 16),
                                            static_cast<uint8_t>(a >> 8), static_cast<uint8_t>(a), port_));
        }
        transport_->link().seek(at, atOnce_);
    }

    SideFn side_;
    std::unique_ptr<tesser::UdpTransport> transport_;
    bool polled_ = false;  // no worker task: poll() does its work
    uint16_t port_ = 0;
    uint32_t tunnelIp_ = 0;
    size_t atOnce_ = 0;
    uint8_t tunnelPrefix_ = 0;
    uint16_t tunnelMtu_ = 0;
    std::vector<uint32_t> seek_;
};

}  // namespace

UdpApiTransport* espUdpApi() {
    static EspUdpApi udp;
    return &udp;
}

}  // namespace tesserkit

#endif
