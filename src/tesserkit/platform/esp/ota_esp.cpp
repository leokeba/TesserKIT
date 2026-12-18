// The OTA slots: writing the next one, confirming and rolling back.
#if defined(ESP_PLATFORM)

#include "tesserkit/platform.h"

#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"

namespace tesserkit {

using tesser::Check;
using tesser::Status;

namespace {

class EspOta : public Ota {
public:
    uint32_t nextSlotSize() override {
        const esp_partition_t* p = esp_ota_get_next_update_partition(nullptr);
        return p ? p->size : 0;
    }
    Check open(uint32_t size) override {
        abort();
        target_ = esp_ota_get_next_update_partition(nullptr);
        if (!target_) return Check::fail(Status::NotAllowed, "no OTA slot");
        // A known size is erased in 64 KB blocks just ahead of the bytes
        // written (write()): a 1 MB upload took 14 s instead of 25 s erasing
        // sector by sector as it arrived (ESP32, 2026-10-10), and no erase
        // starves the idle task long enough for the task watchdog, as erasing
        // a whole image at once does. An unknown size is erased as written.
        size_ = size > target_->size ? target_->size : size;
        erased_ = size_ ? kBlock : 0;
#ifdef OTA_WITH_SEQUENTIAL_WRITES
        esp_err_t err = esp_ota_begin(target_, size_ ? kBlock : OTA_WITH_SEQUENTIAL_WRITES, &handle_);
#else
        esp_err_t err = esp_ota_begin(target_, size_ ? kBlock : OTA_SIZE_UNKNOWN, &handle_);
#endif
        written_ = 0;
        if (err != ESP_OK) {
            handle_ = 0;
            return Check::fail(Status::Internal, "couldn't start the update");
        }
        return Check::ok();
    }
    Check write(const uint8_t* data, size_t len) override {
        if (!handle_) return Check::fail(Status::Internal, "no update in progress");
        while (size_ && written_ + len > erased_ && erased_ < target_->size) {
            uint32_t n = target_->size - erased_ < kBlock ? target_->size - erased_ : kBlock;
            if (esp_partition_erase_range(target_, erased_, n) != ESP_OK) {
                return Check::fail(Status::Internal, "flash erase failed");
            }
            erased_ += n;
        }
        written_ += len;
        esp_err_t err = esp_ota_write(handle_, data, len);
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) return Check::fail(Status::InvalidValue, "not an app image for this chip");
        if (err == ESP_ERR_INVALID_SIZE) return Check::fail(Status::TooLarge, "image larger than the slot");
        if (err != ESP_OK) return Check::fail(Status::Internal, "flash write failed");
        return Check::ok();
    }
    Check finish() override {
        if (!handle_) return Check::fail(Status::Internal, "no update in progress");
        esp_err_t err = esp_ota_end(handle_);
        handle_ = 0;
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) return Check::fail(Status::InvalidValue, "image verification failed");
        if (err != ESP_OK) return Check::fail(Status::Internal, "couldn't finish the update");
        if (esp_ota_set_boot_partition(target_) != ESP_OK) return Check::fail(Status::Internal, "couldn't select the new image");
        return Check::ok();
    }
    void abort() override {
        if (handle_) esp_ota_abort(handle_);
        handle_ = 0;
    }
    bool pending() override {
        esp_ota_img_states_t state;
        const esp_partition_t* running = esp_ota_get_running_partition();
        return running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
               state == ESP_OTA_IMG_PENDING_VERIFY;
    }
    bool confirm() override { return esp_ota_mark_app_valid_cancel_rollback() == ESP_OK; }
    Check rollback() override {
        const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
        esp_app_desc_t desc;
        if (!other || esp_ota_get_partition_description(other, &desc) != ESP_OK) {
            return Check::fail(Status::NotAllowed, "no previous firmware");
        }
        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(other, &state) == ESP_OK &&
            (state == ESP_OTA_IMG_INVALID || state == ESP_OTA_IMG_ABORTED)) {
            return Check::fail(Status::NotAllowed, "the previous firmware failed");
        }
        if (esp_ota_set_boot_partition(other) != ESP_OK) return Check::fail(Status::Internal, "the previous firmware is damaged");
        return Check::ok();
    }

    // The running image's length, read from its headers as esptool wrote
    // them: the image header (24 bytes: the magic 0xE9, the number of
    // segments at 1, whether a SHA-256 is appended at 23), each segment's
    // 8-byte header and its data, then padding and a checksum byte up to
    // the next 16-byte boundary, then the hash. The slot is larger: sending
    // it whole would send its erased tail.
    uint32_t runningSize() override {
        const esp_partition_t* p = esp_ota_get_running_partition();
        uint8_t h[24];
        if (!p || esp_partition_read(p, 0, h, sizeof(h)) != ESP_OK || h[0] != 0xE9) return 0;
        uint32_t at = sizeof(h);
        for (uint8_t i = 0; i < h[1]; i++) {
            uint8_t seg[8];
            if (at + sizeof(seg) > p->size || esp_partition_read(p, at, seg, sizeof(seg)) != ESP_OK) return 0;
            uint32_t len = static_cast<uint32_t>(seg[4]) | static_cast<uint32_t>(seg[5]) << 8 |
                           static_cast<uint32_t>(seg[6]) << 16 | static_cast<uint32_t>(seg[7]) << 24;
            if (len > p->size) return 0;
            at += static_cast<uint32_t>(sizeof(seg)) + len;
        }
        at += 16 - at % 16;     // padding, then the checksum as the boundary's last byte
        if (h[23] == 1) at += 32;  // the appended SHA-256
        return at <= p->size ? at : 0;
    }
    int readRunning(uint32_t offset, uint8_t* buf, size_t len) override {
        const esp_partition_t* p = esp_ota_get_running_partition();
        if (!p || offset >= p->size) return -1;
        if (len > p->size - offset) len = p->size - offset;
        return esp_partition_read(p, offset, buf, len) == ESP_OK ? static_cast<int>(len) : -1;
    }

private:
    static constexpr uint32_t kBlock = 0x10000;  // erased at once
    esp_ota_handle_t handle_ = 0;
    uint32_t size_ = 0;     // announced; 0: unknown, erased by esp_ota_write
    uint32_t erased_ = 0;   // bytes of the slot erased
    uint32_t written_ = 0;
    const esp_partition_t* target_ = nullptr;
};

}  // namespace

#if defined(ARDUINO)
// Arduino-ESP32 confirms a new image at boot unless the sketch defines this:
// Firmware confirms it itself once the device has been online (DESIGN.md
// §5.4), so a crashing update still rolls back.
extern "C" bool verifyRollbackLater() { return true; }
#endif

Ota* espOta() {
    static EspOta ota;
    return &ota;
}

}  // namespace tesserkit

#endif
