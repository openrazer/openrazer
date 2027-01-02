// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (c) 2015 Terri Cain <terri@dolphincorp.co.uk>
 */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/usb/input.h>
#include <linux/hid.h>
#include <linux/random.h>
#include <linux/ctype.h>
#include <linux/delay.h>

#include "razerkraken_driver.h"
#include "razercommon.h"

/*
 * Version Information
 */
#define DRIVER_DESC "Razer Keyboard Device Driver"

MODULE_AUTHOR(DRIVER_AUTHOR);
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_VERSION(DRIVER_VERSION);
MODULE_LICENSE(DRIVER_LICENSE);

/**
 * Print report to syslog
 */
/*
static void print_erroneous_kraken_request_report(struct razer_kraken_request_report* report, char* driver_name, char* message)
{
    printk(KERN_WARNING "%s: %s. Report ID: %02x dest: %02x length: %02x ADDR: %02x%02x Args: %02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x .\n",
           driver_name,
           message,
           report->report_id,
           report->destination,
           report->length,
           report->addr_h,
           report->addr_l,
           report->arguments[0], report->arguments[1], report->arguments[2], report->arguments[3], report->arguments[4], report->arguments[5],
           report->arguments[6], report->arguments[7], report->arguments[8], report->arguments[9], report->arguments[10], report->arguments[11],
           report->arguments[12], report->arguments[13], report->arguments[14], report->arguments[15]);
}
*/

static int razer_kraken_send_control_msg(struct hid_device *hdev,struct razer_kraken_request_report* report, unsigned char skip)
{
    struct usb_device *usb_dev = hid_to_usb_dev(hdev);
    int ret;

    // Send usb control message
    ret = usb_control_msg_send(usb_dev,
                               0, // endpoint to send the message to
                               HID_REQ_SET_REPORT, // USB message request value (0x09)
                               USB_TYPE_CLASS | USB_RECIP_INTERFACE | USB_DIR_OUT, // USB message request type value (0x21)
                               0x0204, // USB message value
                               0x0003, // USB message index value
                               report, // pointer to the data to send
                               sizeof(*report), // length in bytes of the data to send
                               USB_CTRL_SET_TIMEOUT, // time in msecs to wait for the message to complete before timing out
                               GFP_KERNEL);

    // Wait
    if(skip != 1) {
        msleep(report->length * 15);
    }

    if (ret)
        hid_warn(hdev, "Failed to send USB control message: %d\n", ret);

    return ret;
}

/**
 * Get a request report
 *
 * report_id - The type of report
 * destination - where data is going (like ram)
 * length - amount of data
 * address - where to write data to
 */
static struct razer_kraken_request_report get_kraken_request_report(unsigned char report_id, unsigned char destination, unsigned char length, unsigned short address)
{
    struct razer_kraken_request_report report;
    memset(&report, 0, sizeof(struct razer_kraken_request_report));

    report.report_id = report_id;
    report.destination = destination;
    report.length = length;
    report.addr_h = (address >> 8);
    report.addr_l = (address & 0xFF);

    return report;
}

/**
 * Get a union containing the effect bitfield
 */
static union razer_kraken_effect_byte get_kraken_effect_byte(void)
{
    union razer_kraken_effect_byte effect_byte;
    memset(&effect_byte, 0, sizeof(union razer_kraken_effect_byte));

    return effect_byte;
}

/**
 * Get the current effect
 */
static unsigned char get_current_effect(struct device *dev)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report report = get_kraken_request_report(0x04, 0x00, 0x01, device->led_mode_address);
    int is_mutex_locked = mutex_is_locked(&device->lock);
    unsigned char result = 0;

    // Lock if there isn't already a lock, otherwise skip, essentially emulate a rentrant lock
    if(is_mutex_locked == 0) {
        mutex_lock(&device->lock);
    }

    device->data[0] = 0x00;
    razer_kraken_send_control_msg(device->hdev, &report, 1);
    msleep(25); // Sleep 20ms

    // Check for actual data
    if(device->data[0] == 0x05) {
        result = device->data[1];
    } else {
        dev_err(dev, "razerkraken: Did not manage to get report\n");
    }

    // Unlock if there isn't already a lock (as there would be by now), otherwise skip as reusing existing lock
    if(is_mutex_locked == 0) {
        mutex_unlock(&device->lock);
    }

    return result;
}

static unsigned int get_rgb_from_addr(struct device *dev, unsigned short address, unsigned char len, char* buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report report = get_kraken_request_report(0x04, 0x00, len, address);
    int is_mutex_locked = mutex_is_locked(&device->lock);
    unsigned char written = 0;

    // Lock if there isn't already a lock, otherwise skip, essentially emulate a rentrant lock
    if(is_mutex_locked == 0) {
        mutex_lock(&device->lock);
    }

    device->data[0] = 0x00;
    razer_kraken_send_control_msg(device->hdev, &report, 1);
    msleep(25); // Sleep 20ms

    // Check for actual data
    if(device->data[0] == 0x05) {
        //dev_err(dev, "razerkraken: Got %02x%02x%02x %02x\n", device->data[1], device->data[2], device->data[3], device->data[4]);
        memcpy(buf, &device->data[1], len);
        written = len;
    } else {
        dev_err(dev, "razerkraken: Did not manage to get report\n");
    }

    // Unlock if there isn't already a lock (as there would be by now), otherwise skip as reusing existing lock
    if(is_mutex_locked == 0) {
        mutex_unlock(&device->lock);
    }

    return written;
}

/*
 * Kraken V4, see razerkraken_driver.h for the protocol
 */

static bool razer_kraken_is_v4(unsigned short pid)
{
    return pid == USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRED || pid == USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRELESS;
}

// Requests include the report ID in the XOR, replies skip it.
static u8 razer_kraken_v4_crc(const u8 *data, unsigned int start)
{
    u8 crc = 0;
    unsigned int i;

    for (i = start; i < offsetof(struct razer_kraken_v4_report, crc); i++)
        crc ^= data[i];

    return crc;
}

/**
 * Send the report prepared in v4->request. The caller holds device->lock.
 */
static int razer_kraken_v4_send(struct razer_kraken_v4 *v4)
{
    struct razer_kraken_v4_report *request = v4->request;
    struct hid_device *hdev = v4->device->hdev;
    unsigned char *data = (unsigned char *)request;
    int ret;

    request->report_id = KRAKEN_V4_REPORT_ID;
    request->transaction_id = KRAKEN_V4_TRANSACTION_ID;
    request->target = v4->device->usb_pid == USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRELESS ? 0x80 : 0x00;

    // RGB frames carry no checksum
    if (request->command_class == 0x00)
        request->crc = razer_kraken_v4_crc(data, 0);

    hid_dbg(hdev, "tx: %*ph\n", (int)sizeof(*request), data);

    // Fills in the interface number, which is 3 in the listing in #2298 and 5 on other headsets
    ret = hid_hw_raw_request(hdev, KRAKEN_V4_REPORT_ID, data, sizeof(*request), HID_OUTPUT_REPORT, HID_REQ_SET_REPORT);

    // Synapse leaves at least 10ms between commands on the Kraken V4 Pro
    usleep_range(10000, 11000);

    if (ret != sizeof(*request)) {
        hid_warn(hdev, "razerkraken: Failed to send report: %d\n", ret);
        return ret < 0 ? ret : -EIO;
    }

    return 0;
}

/**
 * Prepare a class 0 command carrying "len" parameter bytes
 */
static void razer_kraken_v4_prepare_command(struct razer_kraken_v4 *v4, unsigned char command, const unsigned char *params, unsigned char len)
{
    struct razer_kraken_v4_report *request = v4->request;

    memset(request, 0, sizeof(*request));
    request->data_size = len + 4;
    request->arguments[0] = command;
    request->arguments[2] = len;
    if (len)
        memcpy(&request->arguments[3], params, len);
}

static int razer_kraken_v4_set(struct razer_kraken_v4 *v4, unsigned char command, unsigned char value)
{
    razer_kraken_v4_prepare_command(v4, command, &value, 1);
    return razer_kraken_v4_send(v4);
}

/**
 * Send a command and copy up to "out_len" bytes of the reply. The caller holds device->lock.
 */
static int razer_kraken_v4_query(struct razer_kraken_v4 *v4, unsigned char command, const unsigned char *params, unsigned char len, unsigned char *out, size_t out_len)
{
    unsigned long flags;
    int ret;

    spin_lock_irqsave(&v4->reply_lock, flags);
    reinit_completion(&v4->reply_done);
    v4->reply_command = command;
    v4->reply_min_len = command == KRAKEN_V4_CMD_SERIAL ? 1 : out_len;
    v4->reply_wanted = true;
    spin_unlock_irqrestore(&v4->reply_lock, flags);

    razer_kraken_v4_prepare_command(v4, command, params, len);
    ret = razer_kraken_v4_send(v4);
    if (!ret && !wait_for_completion_timeout(&v4->reply_done, msecs_to_jiffies(KRAKEN_V4_REPLY_TIMEOUT_MS)))
        ret = -ETIMEDOUT;

    spin_lock_irqsave(&v4->reply_lock, flags);
    v4->reply_wanted = false;
    if (!ret) {
        if (v4->reply.status == RAZER_CMD_SUCCESSFUL || v4->reply.status == 0x00)
            memcpy(out, &v4->reply.arguments[3], min_t(size_t, out_len, v4->reply.arguments[2]));
        else
            ret = -EIO;
    }
    spin_unlock_irqrestore(&v4->reply_lock, flags);

    return ret;
}

static int razer_kraken_v4_get(struct razer_kraken_v4 *v4, unsigned char command, unsigned char *out, size_t len)
{
    return razer_kraken_v4_query(v4, command, NULL, 0, out, len);
}

/**
 * Change a setting that the headset stores. Unlike razer_kraken_v4_set, this checks that it did.
 */
static int razer_kraken_v4_store(struct razer_kraken_v4 *v4, unsigned char command, const unsigned char *params, unsigned char len)
{
    unsigned char result;
    int ret = razer_kraken_v4_query(v4, command | KRAKEN_V4_CMD_STORE, params, len, &result, 1);

    if (ret)
        return ret;

    return result ? -EIO : 0;
}

/**
 * Send v4->frame to the LEDs, dimmed to the current brightness. The caller holds device->lock.
 */
static int razer_kraken_v4_send_frame(struct razer_kraken_v4 *v4)
{
    struct razer_kraken_v4_report *request = v4->request;
    int i;

    memset(request, 0, sizeof(*request));
    request->data_size = 5 + sizeof(v4->frame);
    request->command_class = 0x0F;
    request->command_id = 0x03;
    // Arguments are laid out like the extended matrix custom frame of other devices
    request->arguments[4] = KRAKEN_V4_LED_COUNT - 1;
    for (i = 0; i < sizeof(v4->frame); i++)
        request->arguments[5 + i] = DIV_ROUND_CLOSEST(v4->frame[i] * v4->brightness, 255);

    return razer_kraken_v4_send(v4);
}

static int razer_kraken_v4_show_frame(struct razer_kraken_v4 *v4)
{
    int ret = razer_kraken_v4_send_frame(v4);

    // Frames are already dimmed, so keep the headset from dimming them again. Firmware 1.6.0.0
    // does that, although #2298 says that its brightness does not apply to frames.
    if (!ret && !v4->show_frame)
        ret = razer_kraken_v4_set(v4, KRAKEN_V4_CMD_BRIGHTNESS, 0xFF);

    if (!ret) {
        v4->show_frame = true;
        mod_delayed_work(system_freezable_wq, &v4->refresh, msecs_to_jiffies(KRAKEN_V4_REFRESH_MS));
    }

    return ret;
}

/*
 * The headset loses its colour when it is switched off. Resend a steady frame
 * every 5s, as Synapse does on the Kraken V4 Pro, to bring it back.
 */
static void razer_kraken_v4_refresh(struct work_struct *work)
{
    struct razer_kraken_v4 *v4 = container_of(to_delayed_work(work), struct razer_kraken_v4, refresh);

    mutex_lock(&v4->device->lock);
    if (v4->show_frame) {
        razer_kraken_v4_send_frame(v4);
        queue_delayed_work(system_freezable_wq, &v4->refresh, msecs_to_jiffies(KRAKEN_V4_REFRESH_MS));
    }
    mutex_unlock(&v4->device->lock);
}

static int razer_kraken_v4_set_colour(struct razer_kraken_device *device, const unsigned char *rgb)
{
    struct razer_kraken_v4 *v4 = device->v4;
    int i, ret;

    mutex_lock(&device->lock);
    for (i = 0; i < KRAKEN_V4_LED_COUNT; i++)
        memcpy(&v4->frame[i * 3], rgb, 3);
    ret = razer_kraken_v4_show_frame(v4);
    mutex_unlock(&device->lock);

    return ret;
}

/* Show what was written to matrix_custom_frame */
static int razer_kraken_v4_show_custom(struct razer_kraken_device *device)
{
    int ret;

    mutex_lock(&device->lock);
    memcpy(device->v4->frame, device->v4->custom, sizeof(device->v4->frame));
    ret = razer_kraken_v4_show_frame(device->v4);
    mutex_unlock(&device->lock);

    return ret;
}

static bool razer_kraken_v4_valid_payload(const struct razer_kraken_v4_report *reply, size_t min_len)
{
    u8 len = reply->arguments[2];

    // Error replies need no payload. Let the waiting reader handle the status.
    if (reply->status != RAZER_CMD_SUCCESSFUL && reply->status != 0x00)
        return true;

    // data_size includes the target and three argument header bytes. Allow trailing data.
    return len >= min_len && len <= sizeof(reply->arguments) - 3 &&
           reply->data_size >= len + 4 && reply->data_size <= sizeof(reply->arguments) + 1;
}

static void razer_kraken_v4_raw_event(struct razer_kraken_v4 *v4, const u8 *data, int size)
{
    const struct razer_kraken_v4_report *reply = (const void *)data;
    unsigned long flags;

    // Other report IDs are volume keys and the like
    if (size < 1 || data[0] != KRAKEN_V4_REPORT_ID)
        return;

    hid_dbg(v4->device->hdev, "rx: %*ph\n", min(size, 64), data);
    if (size != sizeof(*reply) || reply->crc != razer_kraken_v4_crc(data, 1))
        return;

    spin_lock_irqsave(&v4->reply_lock, flags);
    // The headset also sends unsolicited events, and "busy" before an answer
    if (v4->reply_wanted && reply->arguments[0] == v4->reply_command &&
        reply->arguments[1] == 0x01 && reply->status != RAZER_CMD_BUSY &&
        razer_kraken_v4_valid_payload(reply, v4->reply_min_len)) {
        v4->reply = *reply;
        v4->reply_wanted = false;
        complete(&v4->reply_done);
    }
    spin_unlock_irqrestore(&v4->reply_lock, flags);
}

static int razer_kraken_v4_init(struct razer_kraken_device *device)
{
    struct razer_kraken_v4 *v4;

    v4 = kzalloc_obj(*v4);
    if (!v4)
        return -ENOMEM;

    v4->request = kzalloc_obj(*v4->request);
    if (!v4->request) {
        kfree(v4);
        return -ENOMEM;
    }

    v4->device = device;
    v4->brightness = 0xFF;
    spin_lock_init(&v4->reply_lock);
    init_completion(&v4->reply_done);
    INIT_DELAYED_WORK(&v4->refresh, razer_kraken_v4_refresh);
    device->v4 = v4;

    return 0;
}

static void razer_kraken_v4_free(struct razer_kraken_device *device)
{
    if (!device->v4)
        return;

    cancel_delayed_work_sync(&device->v4->refresh);
    if (device->v4->opened)
        hid_hw_close(device->hdev);
    kfree(device->v4->request);
    kfree(device->v4);
    device->v4 = NULL;
}

static ssize_t razer_kraken_v4_read_serial(struct razer_kraken_device *device, char *buf)
{
    unsigned char raw[KRAKEN_V4_SERIAL_LEN] = {0};
    ssize_t ret;
    int i;

    mutex_lock(&device->lock);
    // Only cached once it reads: behind the dongle the headset may be off
    if (device->serial[0] == '\0' && !razer_kraken_v4_get(device->v4, KRAKEN_V4_CMD_SERIAL, raw, sizeof(raw))) {
        for (i = 0; i < sizeof(raw) && isascii(raw[i]) && isalnum(raw[i]); i++)
            device->serial[i] = raw[i];
    }
    ret = sysfs_emit(buf, "%s\n", device->serial);
    mutex_unlock(&device->lock);

    return ret;
}

static ssize_t razer_kraken_v4_read_firmware_version(struct razer_kraken_device *device, char *buf)
{
    unsigned char version[2];

    mutex_lock(&device->lock);
    if (device->firmware_version[0] != 1 &&
        !razer_kraken_v4_get(device->v4, KRAKEN_V4_CMD_FIRMWARE, version, sizeof(version))) {
        device->firmware_version[0] = 1;
        device->firmware_version[1] = version[0];
        device->firmware_version[2] = version[1];
    }
    mutex_unlock(&device->lock);

    return sysfs_emit(buf, "v%d.%d\n", device->firmware_version[1], device->firmware_version[2]);
}

/**
 * Read device file "charge_level"
 *
 * Returns 0-255, or -1 if the battery level is unavailable
 */
static ssize_t razer_attr_read_charge_level(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    unsigned char percent = 0;
    int ret;

    mutex_lock(&device->lock);
    ret = razer_kraken_v4_get(device->v4, KRAKEN_V4_CMD_BATTERY, &percent, 1);
    mutex_unlock(&device->lock);

    if (ret || percent > 100)
        return sysfs_emit(buf, "-1\n");

    // Rounded up: the daemon scales back to percent and clients truncate
    return sysfs_emit(buf, "%d\n", DIV_ROUND_UP(percent * 255, 100));
}

/**
 * Read device file "charge_status"
 *
 * Returns 1 if charging
 */
static ssize_t razer_attr_read_charge_status(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    unsigned char charging = 0;
    int ret;

    mutex_lock(&device->lock);
    ret = razer_kraken_v4_get(device->v4, KRAKEN_V4_CMD_CHARGING, &charging, 1);
    mutex_unlock(&device->lock);

    return sysfs_emit(buf, "%d\n", !ret && charging != 0x00 && charging != 0xFF);
}

/**
 * Read device file "device_idle_time"
 *
 * Returns the power saving timeout in seconds, 0 if it is off
 */
static ssize_t razer_attr_read_device_idle_time(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_v4 *v4 = device->v4;
    unsigned char minutes;
    ssize_t ret;

    mutex_lock(&device->lock);
    // Clients read this for every device they list, so don't fail while the headset is switched off
    if (!razer_kraken_v4_get(v4, KRAKEN_V4_CMD_IDLE_TIME, &minutes, 1))
        v4->idle_minutes = minutes;
    ret = sysfs_emit(buf, "%d\n", v4->idle_minutes * 60);
    mutex_unlock(&device->lock);

    return ret;
}

/**
 * Write device file "device_idle_time"
 *
 * The headset takes 15 to 60 minutes, or 0 to turn power saving off
 */
static ssize_t razer_attr_write_device_idle_time(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_v4 *v4 = device->v4;
    unsigned char minutes = 0;
    unsigned short seconds;
    int ret;

    if (kstrtou16(buf, 10, &seconds))
        return -EINVAL;

    if (seconds)
        minutes = clamp(DIV_ROUND_UP(seconds, 60), KRAKEN_V4_IDLE_MIN_MINUTES, KRAKEN_V4_IDLE_MAX_MINUTES);

    mutex_lock(&device->lock);
    ret = razer_kraken_v4_store(v4, KRAKEN_V4_CMD_IDLE_TIME, &minutes, 1);
    if (!ret)
        v4->idle_minutes = minutes;
    mutex_unlock(&device->lock);

    return ret ? ret : count;
}

/**
 * Read device file "headphone_eq"
 *
 * Returns the gain in dB at 31, 63, 125, 250, 500, 1000, 2000, 4000, 8000 and 16000 Hz
 */
static ssize_t razer_attr_read_headphone_eq(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    s8 gains[KRAKEN_V4_EQ_BANDS];
    int ret;

    mutex_lock(&device->lock);
    ret = razer_kraken_v4_get(device->v4, KRAKEN_V4_CMD_EQ_BANDS, (unsigned char *)gains, sizeof(gains));
    mutex_unlock(&device->lock);
    if (ret)
        return ret;

    return sysfs_emit(buf, "%d %d %d %d %d %d %d %d %d %d\n", gains[0], gains[1], gains[2], gains[3], gains[4], gains[5], gains[6], gains[7], gains[8], gains[9]);
}

/**
 * Write device file "headphone_eq"
 *
 * Ten gains from -12 to 12, in the same order
 */
static ssize_t razer_attr_write_headphone_eq(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    const unsigned char preset = KRAKEN_V4_EQ_CUSTOM;
    unsigned char gains[KRAKEN_V4_EQ_BANDS];
    const char *pos = buf;
    int i, ret;

    for (i = 0; i < sizeof(gains); i++) {
        int gain, used;

        if (sscanf(pos, "%d%n", &gain, &used) != 1 || gain < -KRAKEN_V4_EQ_MAX_GAIN || gain > KRAKEN_V4_EQ_MAX_GAIN)
            return -EINVAL;

        gains[i] = gain;
        pos += used;
    }

    if (*skip_spaces(pos))
        return -EINVAL;

    mutex_lock(&device->lock);
    // The presets are only a number that the headset remembers for Synapse. It always plays these gains.
    ret = razer_kraken_v4_store(device->v4, KRAKEN_V4_CMD_EQ_PRESET, &preset, 1);
    if (!ret)
        ret = razer_kraken_v4_store(device->v4, KRAKEN_V4_CMD_EQ_BANDS, gains, sizeof(gains));
    mutex_unlock(&device->lock);

    return ret ? ret : count;
}

/**
 * Read device file "sidetone"
 *
 * Returns how loud the headset plays the voice of its user, 0 (off) to 15
 */
static ssize_t razer_attr_read_sidetone(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    unsigned char on, level = 0;
    int ret;

    mutex_lock(&device->lock);
    ret = razer_kraken_v4_get(device->v4, KRAKEN_V4_CMD_SIDETONE, &on, 1);
    if (!ret && on)
        ret = razer_kraken_v4_get(device->v4, KRAKEN_V4_CMD_SIDETONE_LEVEL, &level, 1);
    mutex_unlock(&device->lock);

    return ret ? ret : sysfs_emit(buf, "%d\n", level);
}

/**
 * Write device file "sidetone"
 */
static ssize_t razer_attr_write_sidetone(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    unsigned char on, level;
    int ret;

    if (kstrtou8(buf, 10, &level) || level > KRAKEN_V4_SIDETONE_MAX)
        return -EINVAL;

    on = level > 0;

    mutex_lock(&device->lock);
    ret = razer_kraken_v4_store(device->v4, KRAKEN_V4_CMD_SIDETONE, &on, 1);
    if (!ret && on)
        ret = razer_kraken_v4_store(device->v4, KRAKEN_V4_CMD_SIDETONE_LEVEL, &level, 1);
    mutex_unlock(&device->lock);

    return ret ? ret : count;
}

/**
 * Write device file "matrix_brightness"
 */
static ssize_t razer_attr_write_matrix_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_v4 *v4 = device->v4;
    unsigned char brightness;
    int ret;

    if (kstrtou8(buf, 10, &brightness))
        return -EINVAL;

    mutex_lock(&device->lock);
    v4->brightness = brightness;
    if (v4->show_frame)
        ret = razer_kraken_v4_send_frame(v4);
    else
        ret = razer_kraken_v4_set(v4, KRAKEN_V4_CMD_BRIGHTNESS, brightness);
    mutex_unlock(&device->lock);

    return ret ? ret : count;
}

/**
 * Read device file "matrix_brightness"
 *
 * Returns the last value written
 */
static ssize_t razer_attr_read_matrix_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);

    return sysfs_emit(buf, "%d\n", device->v4->brightness);
}

/**
 * Write device file "matrix_effect_wave"
 *
 * The only built-in effect of the headset. It has no direction setting.
 */
static ssize_t razer_attr_write_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_v4 *v4 = device->v4;
    int ret;

    mutex_lock(&device->lock);
    v4->show_frame = false;
    cancel_delayed_work(&v4->refresh);
    ret = razer_kraken_v4_set(v4, KRAKEN_V4_CMD_EFFECT, KRAKEN_V4_EFFECT_WAVE);
    if (!ret)
        ret = razer_kraken_v4_set(v4, KRAKEN_V4_CMD_BRIGHTNESS, v4->brightness);
    mutex_unlock(&device->lock);

    return ret ? ret : count;
}

/**
 * Write device file "matrix_custom_frame"
 *
 * One or more of: row (always 0), first column, last column, RGB values
 */
static ssize_t razer_attr_write_matrix_custom_frame(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_v4 *v4 = device->v4;
    size_t offset = 0;
    ssize_t ret = count;

    mutex_lock(&device->lock);
    while (offset < count) {
        unsigned char row_id, start_col, stop_col;
        size_t row_length;

        if (offset + 3 > count) {
            dev_warn(dev, "razerkraken: Custom frame is too short\n");
            ret = -EINVAL;
            break;
        }

        row_id = buf[offset++];
        start_col = buf[offset++];
        stop_col = buf[offset++];

        if (row_id != 0 || start_col > stop_col || stop_col >= KRAKEN_V4_LED_COUNT) {
            dev_warn(dev, "razerkraken: Custom frame row %d, columns %d-%d out of range\n", row_id, start_col, stop_col);
            ret = -EINVAL;
            break;
        }

        row_length = (stop_col - start_col + 1) * 3;
        if (offset + row_length > count) {
            dev_warn(dev, "razerkraken: Custom frame is too short\n");
            ret = -EINVAL;
            break;
        }

        memcpy(&v4->custom[start_col * 3], &buf[offset], row_length);
        offset += row_length;
    }
    mutex_unlock(&device->lock);

    return ret;
}

/**
 * Read device file "version"
 *
 * Returns a string
 */
static ssize_t razer_attr_read_version(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sysfs_emit(buf, "%s\n", DRIVER_VERSION);
}

/**
 * Read device file "device_type"
 *
 * Returns friendly string of device type
 */
static ssize_t razer_attr_read_device_type(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);

    char *device_type;

    switch (device->usb_pid) {
    case USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC:
    case USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC_ALT:
        device_type = "Razer Kraken 7.1";
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN:
        device_type = "Razer Kraken 7.1 Chroma"; // Rainie
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_V2:
        device_type = "Razer Kraken 7.1 V2"; // Kylie
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_TE:
        device_type = "Razer Kraken Tournament Edition";
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_ULTIMATE:
        device_type = "Razer Kraken Ultimate";
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_V2:
        device_type = "Razer Kraken Kitty V2";
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRED:
        device_type = "Razer Kraken V4 (Wired)";
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRELESS:
        device_type = "Razer Kraken V4 (Wireless)";
        break;

    default:
        device_type = "Unknown Device";
    }

    return sysfs_emit(buf, "%s\n", device_type);
}

/**
 * Write device file "test"
 *
 * Does nothing
 */
static ssize_t razer_attr_write_test(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return count;
}

/**
 * Read device file "test"
 *
 * Returns a string
 */
static ssize_t razer_attr_read_test(struct device *dev, struct device_attribute *attr, char *buf)
{
    return sysfs_emit(buf, "\n");
}

/**
 * Write device file "mode_spectrum"
 *
 * Specrum effect mode is activated whenever the file is written to
 */
static ssize_t razer_attr_write_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report report = get_kraken_request_report(0x04, 0x40, 0x01, device->led_mode_address);
    union razer_kraken_effect_byte effect_byte = get_kraken_effect_byte();

    // Spectrum Cycling | ON
    effect_byte.bits.on_off_static = 1;
    effect_byte.bits.spectrum_cycling = 1;

    report.arguments[0] = effect_byte.value;

    // Lock access to sending USB as adhering to the razer len*15ms delay
    mutex_lock(&device->lock);
    razer_kraken_send_control_msg(device->hdev, &report, 0);
    mutex_unlock(&device->lock);

    return count;
}

/**
 * Write device file "mode_none"
 *
 * None effect mode is activated whenever the file is written to
 */
static ssize_t razer_attr_write_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report report = get_kraken_request_report(0x04, 0x40, 0x01, device->led_mode_address);
    union razer_kraken_effect_byte effect_byte = get_kraken_effect_byte();

    if (device->v4) {
        static const unsigned char off[3];
        int ret = razer_kraken_v4_set_colour(device, off);

        return ret ? ret : count;
    }

    // Spectrum Cycling | OFF
    effect_byte.bits.on_off_static = 0;
    effect_byte.bits.spectrum_cycling = 0;

    report.arguments[0] = effect_byte.value;

    // Lock access to sending USB as adhering to the razer len*15ms delay
    mutex_lock(&device->lock);
    razer_kraken_send_control_msg(device->hdev, &report, 0);
    mutex_unlock(&device->lock);

    return count;
}

/**
 * Write device file "mode_static"
 *
 * Static effect mode is activated whenever the file is written to with 3 bytes
 */
static ssize_t razer_attr_write_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report rgb_report = get_kraken_request_report(0x04, 0x40, count, device->breathing_address[0]);
    struct razer_kraken_request_report effect_report = get_kraken_request_report(0x04, 0x40, 0x01, device->led_mode_address);
    union razer_kraken_effect_byte effect_byte = get_kraken_effect_byte();

    if (count != 3 && count != 4) {
        dev_warn(dev, "razerkraken: Static mode only accepts RGB (3byte) or RGB with intensity (4byte)\n");
        return -EINVAL;
    }

    if (device->v4) {
        int ret = razer_kraken_v4_set_colour(device, (const unsigned char *)buf);

        return ret ? ret : count;
    }

    rgb_report.arguments[0] = buf[0];
    rgb_report.arguments[1] = buf[1];
    rgb_report.arguments[2] = buf[2];

    if(count == 4) {
        rgb_report.arguments[3] = buf[3];
    }

    // ON/Static
    effect_byte.bits.on_off_static = 1;
    effect_report.arguments[0] = effect_byte.value;

    // Lock sending of the 2 commands
    mutex_lock(&device->lock);

    // Basically Kraken Classic doesn't take RGB arguments so only do it for the KrakenV1,V2,Ultimate
    switch(device->usb_pid) {
    case USB_DEVICE_ID_RAZER_KRAKEN:
    case USB_DEVICE_ID_RAZER_KRAKEN_V2:
    case USB_DEVICE_ID_RAZER_KRAKEN_TE:
    case USB_DEVICE_ID_RAZER_KRAKEN_ULTIMATE:
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_V2:
        razer_kraken_send_control_msg(device->hdev, &rgb_report, 0);
        break;
    }

    // Send Set static command
    razer_kraken_send_control_msg(device->hdev, &effect_report, 0);
    mutex_unlock(&device->lock);

    return count;
}

/**
 * Write device file "mode_custom"
 *
 * Custom effect mode is activated whenever the file is written to with 3 bytes
 */
static ssize_t razer_attr_write_matrix_effect_custom(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report rgb_report = get_kraken_request_report(0x04, 0x40, count, device->custom_address);
    struct razer_kraken_request_report effect_report = get_kraken_request_report(0x04, 0x40, 0x01, device->led_mode_address);
    union razer_kraken_effect_byte effect_byte = get_kraken_effect_byte();

    if (device->v4) {
        int ret = razer_kraken_v4_show_custom(device);

        return ret ? ret : count;
    }

    if(count != 3 && count != 4) {
        dev_warn(dev, "razerkraken: Custom mode only accepts RGB (3byte) or RGB with intensity (4byte)\n");
        return -EINVAL;
    }

    rgb_report.arguments[0] = buf[0];
    rgb_report.arguments[1] = buf[1];
    rgb_report.arguments[2] = buf[2];

    if(count == 4) {
        rgb_report.arguments[3] = buf[3];
    }

    // ON/Static
    effect_byte.bits.on_off_static = 1;
    effect_report.arguments[0] = effect_byte.value;

    // Lock sending of the 2 commands
    mutex_lock(&device->lock);
    razer_kraken_send_control_msg(device->hdev, &rgb_report, 1);

    razer_kraken_send_control_msg(device->hdev, &effect_report, 1);
    mutex_unlock(&device->lock);

    return count;
}

/**
 * Read device file "mode_static"
 *
 * Returns 4 bytes for config
 */
static ssize_t razer_attr_read_matrix_effect_static(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);

    if (device->v4) {
        memcpy(buf, device->v4->frame, 3);
        return 3;
    }

    return get_rgb_from_addr(dev, device->breathing_address[0], 0x04, buf);
}

/**
 * Read device file "mode_custom"
 *
 * Returns 4 bytes for config
 */
static ssize_t razer_attr_read_matrix_effect_custom(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);

    if (device->v4) {
        memcpy(buf, device->v4->frame, sizeof(device->v4->frame));
        return sizeof(device->v4->frame);
    }

    return get_rgb_from_addr(dev, device->custom_address, 0x04, buf);
}

/**
 * Write device file "mode_breath"
 *
 * Breathing effect mode is activated whenever the file is written to with 3,6 or 9 bytes
 */
static ssize_t razer_attr_write_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report effect_report = get_kraken_request_report(0x04, 0x40, 0x01, device->led_mode_address);
    union razer_kraken_effect_byte effect_byte = get_kraken_effect_byte();

    // Short circuit here as rainie only does breathing1
    if(device->usb_pid == USB_DEVICE_ID_RAZER_KRAKEN && count != 3) {
        dev_warn(dev, "razerkraken: Breathing mode only accepts RGB (3byte)\n");
        return -EINVAL;
    }

    if(count == 3) {
        struct razer_kraken_request_report rgb_report = get_kraken_request_report(0x04, 0x40, 0x03, device->breathing_address[0]);

        rgb_report.arguments[0] = buf[0];
        rgb_report.arguments[1] = buf[1];
        rgb_report.arguments[2] = buf[2];

        // ON/Static
        effect_byte.bits.on_off_static = 1;
        effect_byte.bits.single_colour_breathing = 1;
        effect_byte.bits.sync = 1;
        effect_report.arguments[0] = effect_byte.value;

        // Lock sending of the 2 commands
        mutex_lock(&device->lock);
        razer_kraken_send_control_msg(device->hdev, &rgb_report, 0);

        razer_kraken_send_control_msg(device->hdev, &effect_report, 0);
        mutex_unlock(&device->lock);
    } else if(count == 6) {
        struct razer_kraken_request_report rgb_report  = get_kraken_request_report(0x04, 0x40, 0x03, device->breathing_address[1]);
        struct razer_kraken_request_report rgb_report2 = get_kraken_request_report(0x04, 0x40, 0x03, device->breathing_address[1]+4); // Address the 2nd set of colours

        rgb_report.arguments[0] = buf[0];
        rgb_report.arguments[1] = buf[1];
        rgb_report.arguments[2] = buf[2];
        rgb_report2.arguments[0] = buf[3];
        rgb_report2.arguments[1] = buf[4];
        rgb_report2.arguments[2] = buf[5];

        // ON/Static
        effect_byte.bits.on_off_static = 1;
        effect_byte.bits.two_colour_breathing = 1;
        effect_byte.bits.sync = 1;
        effect_report.arguments[0] = effect_byte.value;

        // Lock sending of the 2 commands
        mutex_lock(&device->lock);
        razer_kraken_send_control_msg(device->hdev, &rgb_report, 0);

        razer_kraken_send_control_msg(device->hdev, &rgb_report2, 0);

        razer_kraken_send_control_msg(device->hdev, &effect_report, 0);
        mutex_unlock(&device->lock);

    } else if(count == 9) {
        struct razer_kraken_request_report rgb_report  = get_kraken_request_report(0x04, 0x40, 0x03, device->breathing_address[2]);
        struct razer_kraken_request_report rgb_report2 = get_kraken_request_report(0x04, 0x40, 0x03, device->breathing_address[2]+4); // Address the 2nd set of colours
        struct razer_kraken_request_report rgb_report3 = get_kraken_request_report(0x04, 0x40, 0x03, device->breathing_address[2]+8); // Address the 3rd set of colours

        rgb_report.arguments[0] = buf[0];
        rgb_report.arguments[1] = buf[1];
        rgb_report.arguments[2] = buf[2];
        rgb_report2.arguments[0] = buf[3];
        rgb_report2.arguments[1] = buf[4];
        rgb_report2.arguments[2] = buf[5];
        rgb_report3.arguments[0] = buf[6];
        rgb_report3.arguments[1] = buf[7];
        rgb_report3.arguments[2] = buf[8];

        // ON/Static
        effect_byte.bits.on_off_static = 1;
        effect_byte.bits.three_colour_breathing = 1;
        effect_byte.bits.sync = 1;
        effect_report.arguments[0] = effect_byte.value;

        // Lock sending of the 2 commands
        mutex_lock(&device->lock);
        razer_kraken_send_control_msg(device->hdev, &rgb_report, 0);

        razer_kraken_send_control_msg(device->hdev, &rgb_report2, 0);

        razer_kraken_send_control_msg(device->hdev, &rgb_report3, 0);

        razer_kraken_send_control_msg(device->hdev, &effect_report, 0);
        mutex_unlock(&device->lock);

    } else {
        dev_warn(dev, "razerkraken: Breathing mode only accepts RGB (3byte), RGB RGB (6byte) or RGB RGB RGB (9byte)\n");
        return -EINVAL;
    }

    return count;
}

/**
 * Read device file "mode_breath"
 *
 * Returns 4, 8, 12 bytes for config
 */
static ssize_t razer_attr_read_matrix_effect_breath(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    union razer_kraken_effect_byte effect_byte;
    unsigned char num_colours = 1;

    effect_byte.value = get_current_effect(dev);

    if(effect_byte.bits.two_colour_breathing == 1) {
        num_colours = 2;
    } else if(effect_byte.bits.three_colour_breathing == 1) {
        num_colours = 3;
    }

    switch(device->usb_pid) {
    case USB_DEVICE_ID_RAZER_KRAKEN_V2:
    case USB_DEVICE_ID_RAZER_KRAKEN_TE:
    case USB_DEVICE_ID_RAZER_KRAKEN_ULTIMATE:
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_V2:
        switch(num_colours) {
        case 3:
            return get_rgb_from_addr(dev, device->breathing_address[2], 0x0C, buf);
            break;
        case 2:
            return get_rgb_from_addr(dev, device->breathing_address[1], 0x08, buf);
            break;
        default:
            return get_rgb_from_addr(dev, device->breathing_address[0], 0x04, buf);
            break;
        }
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN:
        return get_rgb_from_addr(dev, device->breathing_address[0], 0x04, buf);
        break;

    default:
        dev_warn(dev, "razerkraken: Unknown device\n");
        return -EINVAL;
    }
}

/**
 * Read device file "serial"
 *
 * Returns a string
 */
static ssize_t razer_attr_read_device_serial(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report report = get_kraken_request_report(0x04, 0x20, 0x16, 0x7f00);

    if (device->v4)
        return razer_kraken_v4_read_serial(device, buf);

    // Basically some simple caching
    // Also skips going to device if it doesn't contain the serial
    if(device->serial[0] == '\0') {

        mutex_lock(&device->lock);
        device->data[0] = 0x00;
        razer_kraken_send_control_msg(device->hdev, &report, 1);
        msleep(25); // Sleep 20ms

        // Check for actual data
        if(device->data[0] == 0x05) {
            // Serial is present
            memcpy(device->serial, &device->data[1], 22);
            device->serial[22] = '\0';
        } else {
            dev_err(dev, "razerkraken: Did not manage to get serial from device, using XX01 instead\n");
            device->serial[0] = 'X';
            device->serial[1] = 'X';
            device->serial[2] = '0';
            device->serial[3] = '1';
            device->serial[4] = '\0';
        }
        mutex_unlock(&device->lock);

    }

    return sysfs_emit(buf, "%s\n", device->serial);
}

/**
 * Read device file "get_firmware_version"
 *
 * Returns a string
 */
static ssize_t razer_attr_read_firmware_version(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_kraken_device *device = dev_get_drvdata(dev);
    struct razer_kraken_request_report report = get_kraken_request_report(0x04, 0x20, 0x02, 0x0030);

    if (device->v4)
        return razer_kraken_v4_read_firmware_version(device, buf);

    // Basically some simple caching
    if(device->firmware_version[0] != 1) {

        mutex_lock(&device->lock);
        device->data[0] = 0x00;
        razer_kraken_send_control_msg(device->hdev, &report, 1);
        msleep(25); // Sleep 20ms

        // Check for actual data
        if(device->data[0] == 0x05) {
            // Serial is present
            device->firmware_version[0] = 1;
            device->firmware_version[1] = device->data[1];
            device->firmware_version[2] = device->data[2];
        } else {
            dev_err(dev, "razerkraken: Did not manage to get firmware version from device, using v9.99 instead\n");
            device->firmware_version[0] = 1;
            device->firmware_version[1] = 0x09;
            device->firmware_version[2] = 0x99;
        }
        mutex_unlock(&device->lock);
    }

    return sysfs_emit(buf, "v%x.%x\n", device->firmware_version[1], device->firmware_version[2]);
}

/**
 * Read device file "matrix_current_effect"
 *
 * Returns a string
 */
static ssize_t razer_attr_read_matrix_current_effect(struct device *dev, struct device_attribute *attr, char *buf)
{
    unsigned char current_effect = get_current_effect(dev);

    return sysfs_emit(buf, "%02x\n", current_effect);
}

/**
 * Write device file "device_mode"
 */
static ssize_t razer_attr_write_device_mode(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return count;
}

/**
 * Read device file "device_mode"
 *
 * Returns a string
 */
static ssize_t razer_attr_read_device_mode(struct device *dev, struct device_attribute *attr, char *buf)
{
    buf[0] = 0x00;
    buf[1] = 0x00;

    return 2;
}

/**
 * Set up the device driver files

 *
 * Read only is 0444
 * Write only is 0220
 * Read and write is 0664
 */

static DEVICE_ATTR(test,                    0660, razer_attr_read_test,                       razer_attr_write_test);
static DEVICE_ATTR(version,                 0440, razer_attr_read_version,                    NULL);
static DEVICE_ATTR(device_type,             0440, razer_attr_read_device_type,                NULL);
static DEVICE_ATTR(device_serial,           0440, razer_attr_read_device_serial,              NULL);
static DEVICE_ATTR(device_mode,             0660, razer_attr_read_device_mode,                razer_attr_write_device_mode);
static DEVICE_ATTR(firmware_version,        0440, razer_attr_read_firmware_version,           NULL);

static DEVICE_ATTR(matrix_current_effect,   0440, razer_attr_read_matrix_current_effect,      NULL);
static DEVICE_ATTR(matrix_effect_none,      0220, NULL,                                       razer_attr_write_matrix_effect_none);
static DEVICE_ATTR(matrix_effect_spectrum,  0220, NULL,                                       razer_attr_write_matrix_effect_spectrum);
static DEVICE_ATTR(matrix_effect_static,    0660, razer_attr_read_matrix_effect_static,       razer_attr_write_matrix_effect_static);
static DEVICE_ATTR(matrix_effect_custom,    0660, razer_attr_read_matrix_effect_custom,       razer_attr_write_matrix_effect_custom);
static DEVICE_ATTR(matrix_effect_breath,    0660, razer_attr_read_matrix_effect_breath,       razer_attr_write_matrix_effect_breath);
static DEVICE_ATTR(matrix_effect_wave,      0220, NULL,                                       razer_attr_write_matrix_effect_wave);
static DEVICE_ATTR(matrix_custom_frame,     0220, NULL,                                       razer_attr_write_matrix_custom_frame);
static DEVICE_ATTR(matrix_brightness,       0660, razer_attr_read_matrix_brightness,          razer_attr_write_matrix_brightness);
static DEVICE_ATTR(charge_level,            0440, razer_attr_read_charge_level,               NULL);
static DEVICE_ATTR(charge_status,           0440, razer_attr_read_charge_status,              NULL);
static DEVICE_ATTR(device_idle_time,        0660, razer_attr_read_device_idle_time,           razer_attr_write_device_idle_time);
static DEVICE_ATTR(headphone_eq,            0660, razer_attr_read_headphone_eq,               razer_attr_write_headphone_eq);
static DEVICE_ATTR(sidetone,                0660, razer_attr_read_sidetone,                   razer_attr_write_sidetone);

static void razer_kraken_init(struct razer_kraken_device *dev, struct usb_interface *intf, struct hid_device *hdev)
{
    struct usb_device *usb_dev = interface_to_usbdev(intf);
    unsigned int rand_serial = 0;

    // Initialise mutex
    mutex_init(&dev->lock);
    // Setup values
    dev->hdev = hdev;
    dev->usb_dev = usb_dev;
    dev->usb_interface_protocol = intf->cur_altsetting->desc.bInterfaceProtocol;
    dev->usb_vid = usb_dev->descriptor.idVendor;
    dev->usb_pid = usb_dev->descriptor.idProduct;

    switch(dev->usb_pid) {
    case USB_DEVICE_ID_RAZER_KRAKEN_V2:
    case USB_DEVICE_ID_RAZER_KRAKEN_TE:
    case USB_DEVICE_ID_RAZER_KRAKEN_ULTIMATE:
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_V2:
        dev->led_mode_address = KYLIE_SET_LED_ADDRESS;
        dev->custom_address = KYLIE_CUSTOM_ADDRESS_START;
        dev->breathing_address[0] = KYLIE_BREATHING1_ADDRESS_START;
        dev->breathing_address[1] = KYLIE_BREATHING2_ADDRESS_START;
        dev->breathing_address[2] = KYLIE_BREATHING3_ADDRESS_START;
        break;
    case USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC:
    case USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC_ALT:
    case USB_DEVICE_ID_RAZER_KRAKEN:
        dev->led_mode_address = RAINIE_SET_LED_ADDRESS;
        dev->custom_address = RAINIE_CUSTOM_ADDRESS_START;
        dev->breathing_address[0] = RAINIE_BREATHING1_ADDRESS_START;

        // Get a "random" integer
        get_random_bytes(&rand_serial, sizeof(unsigned int));
        sprintf(dev->serial, "HN%015u", rand_serial);
        break;
    }
}

/**
 * Probe method is ran whenever a device is binded to the driver
 */
static int razer_kraken_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
    int retval = 0;
    struct usb_interface *intf;
    struct usb_device *usb_dev;
    struct razer_kraken_device *dev = NULL;

    if (!hid_is_usb(hdev))
        return -ENODEV;

    intf = to_usb_interface(hdev->dev.parent);
    usb_dev = interface_to_usbdev(intf);

    dev = kzalloc_obj(*dev);
    if(dev == NULL) {
        hid_err(hdev, "out of memory\n");
        return -ENOMEM;
    }

    // Init data
    razer_kraken_init(dev, intf, hdev);

    if (razer_kraken_is_v4(dev->usb_pid)) {
        retval = razer_kraken_v4_init(dev);
        if (retval)
            goto exit_free;
    }

    if(dev->usb_interface_protocol == USB_INTERFACE_PROTOCOL_NONE) {
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_version);                               // Get driver version
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_test);                                  // Test mode
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_device_type);                           // Get string of device type
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_device_serial);                         // Get string of device serial
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_firmware_version);                      // Get string of device fw version
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_device_mode);                           // Get device mode

        switch(dev->usb_pid) {
        case USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC:
        case USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC_ALT:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_none);            // No effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_static);          // Static effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_current_effect);         // Get current effect
            break;
        case USB_DEVICE_ID_RAZER_KRAKEN:
        case USB_DEVICE_ID_RAZER_KRAKEN_V2:
        case USB_DEVICE_ID_RAZER_KRAKEN_TE:
        case USB_DEVICE_ID_RAZER_KRAKEN_ULTIMATE:
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_V2:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_none);            // No effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_spectrum);        // Spectrum effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_static);          // Static effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_custom);          // Custom effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_breath);          // Breathing effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_current_effect);         // Get current effect
            break;
        case USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRED:
        case USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRELESS:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_brightness);             // Brightness
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_none);            // No effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_static);          // Static effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_wave);            // Wave effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_custom);          // Custom effect
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_custom_frame);           // Custom frame
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charge_level);                  // Battery level
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charge_status);                 // Charging status
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_device_idle_time);              // Power saving timeout
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_headphone_eq);                  // Equaliser
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_sidetone);                      // Sidetone
            break;
        }
    }

    dev_set_drvdata(&hdev->dev, dev);

    if(hid_parse(hdev)) {
        hid_err(hdev, "parse failed\n");
        goto exit_free;
    }

    if (hid_hw_start(hdev, HID_CONNECT_DEFAULT)) {
        hid_err(hdev, "hw start failed\n");
        goto exit_free;
    }

    usb_disable_autosuspend(usb_dev);

    // V4 replies arrive on the interrupt endpoint, which has to be polled
    if (dev->v4 && dev->usb_interface_protocol == USB_INTERFACE_PROTOCOL_NONE) {
        if (hid_hw_open(hdev))
            hid_warn(hdev, "razerkraken: Failed to open device, reading from it will not work\n");
        else
            dev->v4->opened = true;
    }

    return 0;

exit_free:
    razer_kraken_v4_free(dev);
    kfree(dev);
    return retval;
}

/**
 * Unbind function
 */
static void razer_kraken_disconnect(struct hid_device *hdev)
{
    struct razer_kraken_device *dev;

    dev = hid_get_drvdata(hdev);

    if(dev->usb_interface_protocol == USB_INTERFACE_PROTOCOL_NONE) {
        device_remove_file(&hdev->dev, &dev_attr_version);                               // Get driver version
        device_remove_file(&hdev->dev, &dev_attr_test);                                  // Test mode
        device_remove_file(&hdev->dev, &dev_attr_device_type);                           // Get string of device type
        device_remove_file(&hdev->dev, &dev_attr_device_serial);                         // Get string of device serial
        device_remove_file(&hdev->dev, &dev_attr_firmware_version);                      // Get string of device fw version
        device_remove_file(&hdev->dev, &dev_attr_device_mode);                           // Get device mode

        switch(dev->usb_pid) {
        case USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC:
        case USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC_ALT:
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_none);            // No effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_static);          // Static effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_current_effect);         // Get current effect
            break;

        case USB_DEVICE_ID_RAZER_KRAKEN:
        case USB_DEVICE_ID_RAZER_KRAKEN_V2:
        case USB_DEVICE_ID_RAZER_KRAKEN_TE:
        case USB_DEVICE_ID_RAZER_KRAKEN_ULTIMATE:
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_V2:
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_none);            // No effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_spectrum);        // Spectrum effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_static);          // Static effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_custom);          // Custom effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_breath);          // Breathing effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_current_effect);         // Get current effect
            break;

        case USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRED:
        case USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRELESS:
            device_remove_file(&hdev->dev, &dev_attr_matrix_brightness);             // Brightness
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_none);            // No effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_static);          // Static effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_wave);            // Wave effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_custom);          // Custom effect
            device_remove_file(&hdev->dev, &dev_attr_matrix_custom_frame);           // Custom frame
            device_remove_file(&hdev->dev, &dev_attr_charge_level);                  // Battery level
            device_remove_file(&hdev->dev, &dev_attr_charge_status);                 // Charging status
            device_remove_file(&hdev->dev, &dev_attr_device_idle_time);              // Power saving timeout
            device_remove_file(&hdev->dev, &dev_attr_headphone_eq);                  // Equaliser
            device_remove_file(&hdev->dev, &dev_attr_sidetone);                      // Sidetone
            break;
        }
    }

    razer_kraken_v4_free(dev);
    hid_hw_stop(hdev);
    kfree(dev);
    hid_info(hdev, "Razer Device disconnected\n");
}

static int razer_raw_event(struct hid_device *hdev, struct hid_report *report, u8 *data, int size)
{
    struct razer_kraken_device *device = dev_get_drvdata(&hdev->dev);

    //dev_warn(dev, "razerkraken: Got raw message %d\n", size);

    if (device->v4) {
        razer_kraken_v4_raw_event(device->v4, data, size);
        return 0;
    }

    if(size == 33) { // Should be a response to a Control packet
        memcpy(device->data, data, size);

    } else {
        hid_warn(hdev, "razerkraken: Got raw message, length: %d\n", size);
    }

    return 0;
}

/**
 * Device ID mapping table
 */
static const struct hid_device_id razer_devices[] = {
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC_ALT) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_V2) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_TE) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_ULTIMATE) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_KITTY_V2) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRED) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRELESS) },
    { 0 }
};

MODULE_DEVICE_TABLE(hid, razer_devices);

/**
 * Describes the contents of the driver
 */
static struct hid_driver razer_kraken_driver = {
    .name = "razerkraken",
    .id_table = razer_devices,
    .probe = razer_kraken_probe,
    .remove = razer_kraken_disconnect,
    .raw_event = razer_raw_event
};

module_hid_driver(razer_kraken_driver);
