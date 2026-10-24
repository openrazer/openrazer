// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (c) 2015 Tim Theede <pez2001@voyagerproject.de>
 *               2015 Terri Cain <terri@dolphincorp.co.uk>
 */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/hid.h>
#include <linux/ctype.h>

#include "razercommon.h"

/*
 * Virtual devices
 *
 * A program that reaches a Razer device by some other way than its own USB
 * interface, for example through a receiver that several devices share, can
 * present it as a uhid device. razerkbd and razermouse bind such a device and
 * send it the same 90-byte reports they send over USB: each one as a feature
 * SET_REPORT followed by a feature GET_REPORT, report number 0, with the 90
 * bytes as they are. The program answers the GET with the device's response,
 * or fails it.
 *
 * Only whoever can write /dev/uhid can create such a device, by default root.
 * The checks below don't make a device trustworthy. They keep the drivers to
 * devices that were made for them: on the virtual bus, with Razer's vendor id,
 * this phys prefix and exactly this report descriptor, and with a product id
 * the driver already lists for USB. The descriptor has one feature report and
 * no input reports, so the drivers' event and input code, which expects a USB
 * device, never runs for a virtual device.
 */
#define RAZER_VIRTUAL_PHYS_PREFIX "openrazer-virtual/v1/"

static const u8 razer_virtual_rdesc[] = {
    0x06, 0x00, 0xff,   /* Usage Page (Vendor Defined 0xff00) */
    0x09, 0x01,         /* Usage (1) */
    0xa1, 0x01,         /* Collection (Application) */
    0x15, 0x00,         /*   Logical Minimum (0) */
    0x26, 0xff, 0x00,   /*   Logical Maximum (255) */
    0x75, 0x08,         /*   Report Size (8) */
    0x95, 0x5a,         /*   Report Count (90) */
    0xb1, 0x02,         /*   Feature (Data, Var, Abs) */
    0xc0,               /* End Collection */
};

static bool razer_is_virtual_device(struct hid_device *hdev)
{
    size_t prefix_len = strlen(RAZER_VIRTUAL_PHYS_PREFIX);
    const char *label = hdev->phys + prefix_len;

    if (hdev->bus != BUS_VIRTUAL || hdev->vendor != USB_VENDOR_ID_RAZER ||
        strncmp(hdev->phys, RAZER_VIRTUAL_PHYS_PREFIX, prefix_len) ||
        hdev->dev_rsize != sizeof(razer_virtual_rdesc) ||
        memcmp(hdev->dev_rdesc, razer_virtual_rdesc, sizeof(razer_virtual_rdesc)))
        return false;

    /* The rest of phys names the device: lower-case letters, digits and '-' */
    if (!*label)
        return false;
    for (; *label; label++) {
        if (!islower(*label) && !isdigit(*label) && *label != '-')
            return false;
    }
    return true;
}

static int razer_virtual_phys_get(char *buf, const struct kernel_param *kp)
{
    return scnprintf(buf, PAGE_SIZE, "%s\n", RAZER_VIRTUAL_PHYS_PREFIX);
}

static int razer_virtual_phys_set(const char *val, const struct kernel_param *kp)
{
    return -EPERM;
}

/*
 * The parameter virtual_phys of razerkbd and razermouse: the phys prefix of
 * the virtual devices the loaded module takes, for a program to read from
 * /sys/module before it creates one. It can't be set.
 */
const struct kernel_param_ops razer_virtual_phys_ops = {
    .get = razer_virtual_phys_get,
    .set = razer_virtual_phys_set,
};

/**
 * Whether the driver being probed may take this device
 *
 * USB devices are matched by the driver's table as before. A virtual device
 * has to pass the checks above, and the table matches it with an entry for
 * any Razer product, so its product id also has to be one the driver lists
 * for USB. The entry adds a way to reach devices, but no devices.
 */
bool razer_can_bind(struct hid_device *hdev)
{
    const struct hid_device_id *id;

    if (hid_is_usb(hdev))
        return true;
    if (!razer_is_virtual_device(hdev))
        return false;
    for (id = hdev->driver->id_table; id->bus; id++) {
        if (id->bus == BUS_USB && id->vendor == hdev->vendor && id->product == hdev->product)
            return true;
    }
    return false;
}

/**
 * Send a report to a virtual device and read its response
 *
 * There's no wait between the two: the program holds the GET until it has
 * the response. uhid turns a failed GET into -EIO.
 */
static int razer_virtual_exchange(struct hid_device *hdev, const void *request, struct razer_report *response)
{
    u8 *buf;
    int len;

    buf = kmemdup(request, sizeof(struct razer_report), GFP_KERNEL);
    if (!buf)
        return -ENOMEM;

    len = hid_hw_raw_request(hdev, 0, buf, sizeof(struct razer_report),
                             HID_FEATURE_REPORT, HID_REQ_SET_REPORT);
    if (len == sizeof(struct razer_report)) {
        memset(buf, 0, sizeof(struct razer_report));
        len = hid_hw_raw_request(hdev, 0, buf, sizeof(struct razer_report),
                                 HID_FEATURE_REPORT, HID_REQ_GET_REPORT);
    }
    if (len == sizeof(struct razer_report) && response)
        memcpy(response, buf, sizeof(struct razer_report));
    kfree(buf);

    /* The program behind the device logs why, so this doesn't */
    if (len < 0) {
        hid_dbg(hdev, "Failed to exchange report with virtual device: %d\n", len);
        return len;
    }
    return len == sizeof(struct razer_report) ? 0 : -EIO;
}

/**
 * Send USB control report to the keyboard
 * USUALLY index = 0x02
 * FIREFLY is 0
 */
int razer_send_control_msg(struct hid_device *hdev, const void *data, u16 size, u16 index, ulong wait)
{
    struct usb_device *usb_dev;
    int ret;

    // A virtual device answers every report, so read the answer and drop it
    if (!hid_is_usb(hdev)) {
        if (size != sizeof(struct razer_report))
            return -EINVAL;
        return razer_virtual_exchange(hdev, data, NULL);
    }

    usb_dev = hid_to_usb_dev(hdev);

    // Send usb control message
    ret = usb_control_msg_send(usb_dev,
                               0, // endpoint to send the message to
                               HID_REQ_SET_REPORT, // USB message request value (0x09)
                               USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_OUT, // USB message request type value (0x21)
                               0x300, // USB message value
                               index, // USB message index value
                               data, // pointer to the data to send
                               size, // length in bytes of the data to send
                               USB_CTRL_SET_TIMEOUT, // time in msecs to wait for the message to complete before timing out
                               GFP_KERNEL);

    // Wait
    fsleep(wait);

    if (ret)
        hid_warn(hdev, "Failed to send USB control message: %d\n", ret);

    return ret;
}

/**
 * Get a response from the razer device
 *
 * Makes a request like normal, this must change a variable in the device as then we
 * tell it give us data and it gives us a report.
 *
 * Supported Devices:
 *   Razer Chroma
 *   Razer Mamba
 *   Razer BlackWidow Ultimate 2013*
 *   Razer Firefly*
 *
 * Request report is the report sent to the device specifying what response we want
 * Response report will get populated with a response
 *
 * Returns 0 when successful, 1 if the report length is invalid.
 */
int razer_get_usb_response(struct hid_device *hdev, uint report_index, struct razer_report* request_report, uint response_index, struct razer_report* response_report, ulong wait)
{
    struct usb_device *usb_dev;
    int err;

    if (WARN_ON(request_report->transaction_id.id == 0x00)) {
        request_report->transaction_id.id = 0xFF;
    }

    /*
     * The program behind a virtual device controls the response, so a bad
     * data_size is an error here, not a warning.
     */
    if (!hid_is_usb(hdev)) {
        err = razer_virtual_exchange(hdev, request_report, response_report);
        if (!err && response_report->data_size > ARRAY_SIZE(response_report->arguments)) {
            response_report->data_size = ARRAY_SIZE(response_report->arguments);
            err = -EINVAL;
        }
        return err;
    }

    usb_dev = hid_to_usb_dev(hdev);

    // Send the request to the device.
    err = razer_send_control_msg(hdev, request_report, sizeof(*request_report), report_index, wait);
    if (err)
        return err;

    // Now ask for response
    err = usb_control_msg_recv(usb_dev,
                               0, // endpoint to send the message to
                               HID_REQ_GET_REPORT, // USB message request value (0x01)
                               USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_IN, // USB message request type value (0xA1)
                               0x300, // USB message value
                               response_index, // USB message index value
                               response_report, // pointer to the data to be filled in by the message
                               sizeof(*response_report), // length in bytes of the data to be received
                               USB_CTRL_SET_TIMEOUT, // time in msecs to wait for the message to complete before timing out
                               GFP_KERNEL);
    if (err) {
        hid_warn(hdev, "Failed to receive USB control message: %d\n", err);
        return err;
    }

    if (WARN_ONCE(response_report->data_size > ARRAY_SIZE(response_report->arguments),
                  "Field data_size %d in response is bigger than arguments\n",
                  response_report->data_size)) {
        /* Sanitize the value since at the moment callers don't respect the return code */
        response_report->data_size = ARRAY_SIZE(response_report->arguments);
        return -EINVAL;
    }

    return err;
}

/**
 * Calculate the checksum for the usb message
 *
 * Checksum byte is stored in the 2nd last byte in the messages payload.
 * The checksum is generated by XORing all the bytes in the report starting
 * at byte number 2 (0 based) and ending at byte 88.
 */
unsigned char razer_calculate_crc(struct razer_report *report)
{
    /*second to last byte of report is a simple checksum*/
    /*just xor all bytes up with overflow and you are done*/
    unsigned char crc = 0;
    unsigned char *_report = (unsigned char*)report;

    unsigned int i;
    for(i = 2; i < 88; i++) {
        crc ^= _report[i];
    }

    return crc;
}

/**
 * Get initialised razer report
 */
struct razer_report get_razer_report(unsigned char command_class, unsigned char command_id, unsigned char data_size)
{
    struct razer_report new_report = {0};
    memset(&new_report, 0, sizeof(struct razer_report));

    new_report.status = 0x00;
    new_report.transaction_id.id = 0x00;
    new_report.remaining_packets = 0x00;
    new_report.protocol_type = 0x00;
    new_report.command_class = command_class;
    new_report.command_id.id = command_id;
    new_report.data_size = data_size;

    return new_report;
}

/**
 * Print report to syslog
 */
void print_erroneous_report(struct hid_device *hdev, struct razer_report* report, const char *message)
{
    hid_warn(hdev, "%s. status: %02x transaction_id.id: %02x remaining_packets: %02x protocol_type: %02x data_size: %02x, command_class: %02x, command_id.id: %02x Params: %02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x .\n",
             message,
             report->status,
             report->transaction_id.id,
             report->remaining_packets,
             report->protocol_type,
             report->data_size,
             report->command_class,
             report->command_id.id,
             report->arguments[0], report->arguments[1], report->arguments[2], report->arguments[3], report->arguments[4], report->arguments[5],
             report->arguments[6], report->arguments[7], report->arguments[8], report->arguments[9], report->arguments[10], report->arguments[11],
             report->arguments[12], report->arguments[13], report->arguments[14], report->arguments[15]);
}

int razer_send_control_msg_old_device(struct hid_device *hdev, const void *data, uint value, uint index, uint size, ulong wait)
{
    struct usb_device *usb_dev;
    int ret;

    // These reports don't fit the virtual device's report
    if (!hid_is_usb(hdev))
        return -ENODEV;

    usb_dev = hid_to_usb_dev(hdev);

    // Send usb control message
    ret = usb_control_msg_send(usb_dev,
                               0, // endpoint to send the message to
                               HID_REQ_SET_REPORT, // USB message request value (0x09)
                               USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_OUT, // USB message request type value (0x21)
                               value, // USB message value
                               index, // USB message index value
                               data, // pointer to the data to send
                               size, // length in bytes of the data to send
                               USB_CTRL_SET_TIMEOUT, // time in msecs to wait for the message to complete before timing out
                               GFP_KERNEL);

    // Wait
    fsleep(wait);

    if (ret)
        hid_warn(hdev, "Failed to send USB control message: %d\n", ret);

    return ret;
}

int razer_send_argb_msg(struct hid_device* hdev, unsigned char channel, size_t size, void const* data)
{
    struct usb_device *usb_dev = hid_to_usb_dev(hdev);
    struct razer_argb_report report = {0};
    int ret;

    if (channel < 5) {
        report.report_id = 0x04;
    } else {
        report.report_id = 0x84;
    }

    report.channel_1 = channel;
    report.channel_2 = channel;

    report.pad = 0;

    report.last_idx = size - 1;

    if (size * 3 > ARRAY_SIZE(report.color_data)) {
        hid_err(hdev, "razer driver: size too big\n");
        return -EINVAL;
    }

    memcpy(report.color_data, data, size * 3);

    // Send usb control message
    ret = usb_control_msg_send(usb_dev,
                               0, // endpoint to send the message to
                               HID_REQ_SET_REPORT, // USB message request value (0x09)
                               USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_OUT, // USB message request type value (0x21)
                               0x300, // USB message value
                               0x01, // USB message index value
                               &report, // pointer to the data to send
                               sizeof(report), // length in bytes of the data to send
                               USB_CTRL_SET_TIMEOUT, // time in msecs to wait for the message to complete before timing out
                               GFP_KERNEL);

    if (ret)
        hid_warn(hdev, "Failed to send USB control message: %d\n", ret);

    return ret;
}
