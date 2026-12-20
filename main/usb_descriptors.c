// Descripteurs USB : une interface MTP (classe 6/1/1) reconnue sans pilote par
// Windows (wpdmtp.inf), plus un descripteur MS OS 1.0 "MTP" par securite.
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "tusb.h"
#include "usb_dev.h"

#define USB_VID      0xCAFE
#define USB_PID      0x4D01     // a changer si les descripteurs changent (cache de pilotes Windows)
#define USB_BCD_DEV  0x0100

#define MS_OS_VENDOR_CODE  0x20

enum { STR_LANGID = 0, STR_MANUFACTURER, STR_PRODUCT, STR_SERIAL, STR_MTP };
enum { ITF_MTP = 0, ITF_TOTAL };

static const tusb_desc_device_t s_device_desc = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = 0,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID,
    .bcdDevice = USB_BCD_DEV,
    .iManufacturer = STR_MANUFACTURER,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_MTP_DESC_LEN)

static const uint8_t s_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_TOTAL, 0, CONFIG_TOTAL_LEN, 0, 200),
    TUD_MTP_DESCRIPTOR(ITF_MTP, STR_MTP, USB_EP_MTP_EVENT, 64, 4, USB_EP_MTP_OUT, USB_EP_MTP_IN, 64),
};

// Descripteur MS OS 1.0 "Extended Compat ID" : interface 0 = "MTP"
static const uint8_t s_ms_compat_id[40] = {
    0x28, 0x00, 0x00, 0x00,             // dwLength
    0x00, 0x01,                         // bcdVersion 1.0
    0x04, 0x00,                         // wIndex : Extended Compat ID
    0x01,                               // bCount
    0, 0, 0, 0, 0, 0, 0,                // reserve
    ITF_MTP,                            // bFirstInterfaceNumber
    0x01,                               // reserve
    'M', 'T', 'P', 0, 0, 0, 0, 0,       // compatibleID
    0, 0, 0, 0, 0, 0, 0, 0,             // subCompatibleID
    0, 0, 0, 0, 0, 0,                   // reserve
};

const uint8_t *tud_descriptor_device_cb(void)
{
    return (const uint8_t *)&s_device_desc;
}

const uint8_t *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return s_config_desc;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void)langid;
    static uint16_t desc[33];
    char product[16];
    const char *str = NULL;

    switch (index) {
    case STR_LANGID:
        desc[1] = 0x0409;
        desc[0] = (uint16_t)((TUSB_DESC_STRING << 8) | 4);
        return desc;
    case STR_MANUFACTURER:
        str = "MTP Sync";
        break;
    case STR_PRODUCT:
        snprintf(product, sizeof(product), "Stick %c", app_role());
        str = product;
        break;
    case STR_SERIAL:
        str = app_serial();
        break;
    case STR_MTP:
        str = "MTP";
        break;
    case 0xEE: {
        // Chaine MS OS 1.0 : "MSFT100" + code de requete vendor
        static const char sig[] = "MSFT100";
        for (int i = 0; i < 7; i++) {
            desc[1 + i] = (uint16_t)sig[i];
        }
        desc[8] = MS_OS_VENDOR_CODE;
        desc[0] = (uint16_t)((TUSB_DESC_STRING << 8) | 18);
        return desc;
    }
    default:
        return NULL;
    }

    size_t n = strlen(str);
    if (n > 32) {
        n = 32;
    }
    for (size_t i = 0; i < n; i++) {
        desc[1 + i] = (uint16_t)(unsigned char)str[i];
    }
    desc[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * n + 2));
    return desc;
}

// Requete vendor de Windows pour lire le descripteur MS OS 1.0.
bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request)
{
    if (stage != CONTROL_STAGE_SETUP) {
        return true;
    }
    if (request->bmRequestType_bit.type == TUSB_REQ_TYPE_VENDOR &&
        request->bRequest == MS_OS_VENDOR_CODE && request->wIndex == 0x0004) {
        return tud_control_xfer(rhport, request, (void *)(uintptr_t)s_ms_compat_id, sizeof(s_ms_compat_id));
    }
    return false;   // STALL : pas d'autres descripteurs MS OS
}
