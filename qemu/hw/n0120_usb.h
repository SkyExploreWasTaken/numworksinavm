#ifndef HW_ARM_N0120_USB_H
#define HW_ARM_N0120_USB_H

#include <stdbool.h>
#include <stdint.h>

typedef struct N0120UsbState N0120UsbState;
typedef struct N0120UsbIpState N0120UsbIpState;

/* USB/IP transfer types (matching USB endpoint bmAttributes & 3) */
enum {
    N0120_USB_XFER_CONTROL = 0,
    N0120_USB_XFER_ISOC    = 1,
    N0120_USB_XFER_BULK    = 2,
    N0120_USB_XFER_INT     = 3,
};

/* USB/IP speeds */
enum {
    N0120_USB_SPEED_LOW  = 1,
    N0120_USB_SPEED_FULL = 2,
    N0120_USB_SPEED_HIGH = 3,
};

/* Implemented in n0120_usbip.c, called by n0120_usb_otg.c */
N0120UsbIpState *n0120_usbip_init(N0120UsbState *usb, uint16_t port);
void n0120_usbip_destroy(N0120UsbIpState *ip);
void n0120_usbip_set_attached(N0120UsbIpState *ip, bool attached);
void n0120_usbip_device_reset(N0120UsbIpState *ip);
void n0120_usbip_complete_urb(N0120UsbIpState *ip, uint32_t seqnum,
                              int32_t status, const uint8_t *data,
                              uint32_t actual_len);

/* Implemented in n0120_usb_otg.c, called by n0120_usbip.c */
bool n0120_usb_is_ready(N0120UsbState *usb);
uint32_t n0120_usb_get_speed(N0120UsbState *usb);
void n0120_usb_host_reset(N0120UsbState *usb);
int n0120_usb_submit_urb(N0120UsbState *usb, uint32_t seqnum,
                         uint8_t ep_num, bool dir_in, uint8_t xfer_type,
                         const uint8_t setup[8], bool has_setup,
                         const uint8_t *out_data, uint32_t len);
void n0120_usb_cancel_urb(N0120UsbState *usb, uint32_t seqnum);

#endif /* HW_ARM_N0120_USB_H */
