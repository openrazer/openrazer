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

#include "razeraccessory_driver.h"
#include "razercommon.h"
#include "razerchromacommon.h"
#include "razermouse_driver.h"

/*
 * Version Information
 */
#define DRIVER_DESC "Razer Accessory Device Driver"
#define RAZER_ACCESSORY_MOUSE_MAX_DPI_STAGES 5
#define RAZER_ACCESSORY_MOUSE_WAIT_MIN_US 31000

MODULE_AUTHOR(DRIVER_AUTHOR);
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_VERSION(DRIVER_VERSION);
MODULE_LICENSE(DRIVER_LICENSE);

/* See razer_dock_pro_shared in razeraccessory_driver.h.  This global list
 * keys those shared structs by usb_device * so the two MOUSE_DOCK_PRO
 * interface probes can share state without allocating parallel copies. */
static LIST_HEAD(dock_pro_shared_list);
static DEFINE_MUTEX(dock_pro_shared_list_lock);

static void razer_dock_pro_shared_release(struct kref *ref)
{
    struct razer_dock_pro_shared *shared = container_of(ref, struct razer_dock_pro_shared, ref);
    list_del(&shared->list);
    kfree(shared);
}

static void razer_dock_pro_link_work(struct work_struct *work)
{
    struct razer_dock_pro_shared *shared = container_of(work, struct razer_dock_pro_shared, link_work);

    mutex_lock(&shared->ctrl_lock);
    if (shared->ctrl_hdev) {
        sysfs_notify(&shared->ctrl_hdev->dev.kobj, NULL, "mouse_connected");
        sysfs_notify(&shared->ctrl_hdev->dev.kobj, NULL, "mouse_reported_dpi");
    }
    mutex_unlock(&shared->ctrl_lock);
}

static void razer_dock_pro_clear_reported_dpi(struct razer_dock_pro_shared *shared)
{
    unsigned long flags;

    spin_lock_irqsave(&shared->nearby_lock, flags);
    shared->reported_dpi_valid = false;
    spin_unlock_irqrestore(&shared->nearby_lock, flags);
}

static struct razer_dock_pro_shared *razer_dock_pro_shared_get(struct usb_device *usb_dev)
{
    struct razer_dock_pro_shared *shared;

    mutex_lock(&dock_pro_shared_list_lock);
    list_for_each_entry(shared, &dock_pro_shared_list, list) {
        if (shared->usb_dev == usb_dev) {
            kref_get(&shared->ref);
            mutex_unlock(&dock_pro_shared_list_lock);
            return shared;
        }
    }

    shared = kzalloc(sizeof(*shared), GFP_KERNEL);
    if (!shared) {
        mutex_unlock(&dock_pro_shared_list_lock);
        return NULL;
    }

    kref_init(&shared->ref);
    shared->usb_dev = usb_dev;
    spin_lock_init(&shared->nearby_lock);
    atomic_set(&shared->link_state, RAZER_DOCK_PRO_LINK_UNKNOWN);
    INIT_WORK(&shared->link_work, razer_dock_pro_link_work);
    mutex_init(&shared->ctrl_lock);
    list_add(&shared->list, &dock_pro_shared_list);

    mutex_unlock(&dock_pro_shared_list_lock);
    return shared;
}

static void razer_dock_pro_shared_put(struct razer_dock_pro_shared *shared)
{
    if (!shared)
        return;
    mutex_lock(&dock_pro_shared_list_lock);
    kref_put(&shared->ref, razer_dock_pro_shared_release);
    mutex_unlock(&dock_pro_shared_list_lock);
}

/**
 * Send report to the device
 */
static int razer_get_report(struct hid_device *hdev, struct razer_report *request, struct razer_report *response)
{
    struct usb_device *usb_dev = hid_to_usb_dev(hdev);

    switch (usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        return razer_get_usb_response(hdev, 0x00, request, 0x00, response, RAZER_NEW_DEVICE_WAIT_MIN_US);
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        return razer_get_usb_response(hdev, 0x03, request, 0x03, response, RAZER_NEW_DEVICE_WAIT_MIN_US);
        break;

    default:
        return razer_get_usb_response(hdev, 0x00, request, 0x00, response, RAZER_ACCESSORY_WAIT_MIN_US);
    }
}

/**
 * Function to send to device, get response, and actually check the response
 */
static int __must_check razer_send_payload(struct razer_accessory_device *device, struct razer_report *request, struct razer_report *response)
{
    int retry;
    int err;

    request->crc = razer_calculate_crc(request);

    for (retry = 5; retry > 0; retry--) {
        mutex_lock(&device->lock);
        err = razer_get_report(device->hdev, request, response);
        mutex_unlock(&device->lock);
        if (err) {
            print_erroneous_report(device->hdev, response, "Invalid Report Length");
            goto retry;
        }

        /* Check the packet number, class and command are the same */
        if (response->remaining_packets != request->remaining_packets ||
            response->command_class != request->command_class ||
            response->command_id.id != request->command_id.id) {
            print_erroneous_report(device->hdev, response, "Response doesn't match request");
            err = -EINVAL;
            goto retry;
        }

        /* Some commands respond with 'busy' but succeed. Treat it as success. */
        if (response->status == RAZER_CMD_SUCCESSFUL ||
            response->status == RAZER_CMD_BUSY)
            return 0;

retry:
        hid_dbg(device->hdev,
                "Sending command failed: %d, response status: %d, retries left: %d\n",
                err, response->status, retry);

        /* otherwise try again after a delay of 10ms... */
        fsleep(10000);
    }

    if (err)
        return err;

    /* Only "valid" but failed responses should reach this */
    switch (response->status) {
    case RAZER_CMD_FAILURE:
        print_erroneous_report(device->hdev, response, "Command failed");
        return -EINVAL;
    case RAZER_CMD_NOT_SUPPORTED:
        print_erroneous_report(device->hdev, response, "Command not supported");
        return -ENOTSUPP;
    case RAZER_CMD_TIMEOUT:
        print_erroneous_report(device->hdev, response, "Command timed out");
        return -ETIMEDOUT;
    default:
        print_erroneous_report(device->hdev, response, "Unknown error");
        WARN_ONCE(1, "Unknown response status received: %d\n", response->status);
        return -EIO;
    }
}

/**
 * Send a mouse command through the Mouse Dock Pro receiver.
 *
 * With quiet_unsupported set, a "not supported" reply returns -ENOTSUPP
 * without logging, so callers can probe which command family the docked
 * mouse speaks and fall back silently.
 *
 * A "busy" reply is retried a few times with the lock released, then
 * returned as -EBUSY so callers can tell a busy RF channel from a lost link.
 */
static int __must_check razer_dock_send_mouse_payload_ext(struct razer_accessory_device *device, struct razer_report *request, struct razer_report *response, bool quiet_unsupported)
{
    int attempt;
    int err;

    request->transaction_id.id = 0x1F;
    request->crc = razer_calculate_crc(request);

    for (attempt = 0; attempt < 3; attempt++) {
        if (attempt)
            fsleep(10000);

        mutex_lock(&device->lock);
        err = razer_get_usb_response(device->hdev, 0x00, request, 0x00, response, RAZER_ACCESSORY_MOUSE_WAIT_MIN_US);
        mutex_unlock(&device->lock);
        if (err) {
            print_erroneous_report(device->hdev, response, "Invalid Mouse Report Length");
            return err;
        }

        if (response->remaining_packets != request->remaining_packets ||
            response->command_class != request->command_class ||
            response->command_id.id != request->command_id.id) {
            print_erroneous_report(device->hdev, response, "Mouse response doesn't match request");
            return -EIO;
        }

        if (response->status != RAZER_CMD_BUSY)
            break;
    }

    switch (response->status) {
    case RAZER_CMD_SUCCESSFUL:
        return 0;
    case RAZER_CMD_BUSY:
        return -EBUSY;
    case RAZER_CMD_FAILURE:
        print_erroneous_report(device->hdev, response, "Mouse command failed");
        return -EIO;
    case RAZER_CMD_NOT_SUPPORTED:
        if (quiet_unsupported)
            return -ENOTSUPP;
        print_erroneous_report(device->hdev, response, "Mouse command not supported");
        return -EIO;
    case RAZER_CMD_TIMEOUT:
        print_erroneous_report(device->hdev, response, "Mouse command timed out");
        return -EIO;
    default:
        return -EIO;
    }
}

static int __must_check razer_dock_send_mouse_payload(struct razer_accessory_device *device, struct razer_report *request, struct razer_report *response)
{
    return razer_dock_send_mouse_payload_ext(device, request, response, false);
}

/**
 * Device mode function
 */
static int razer_set_device_mode(struct razer_accessory_device *device, unsigned char mode, unsigned char param)
{
    struct razer_report request = {0};
    struct razer_report response = {0};

    request = razer_chroma_standard_set_device_mode(mode, param);
    if (device->usb_dev->descriptor.idProduct == USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO)
        request.transaction_id.id = 0xFF;
    else
        request.transaction_id.id = 0x3F;

    return razer_send_payload(device, &request, &response);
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
    struct razer_accessory_device *device = dev_get_drvdata(dev);

    char *device_type;

    switch (device->usb_pid) {
    case USB_DEVICE_ID_RAZER_FIREFLY:
        device_type = "Razer Firefly";
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        device_type = "Razer Firefly V2";
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
        device_type = "Razer Firefly V2 Pro";
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
        device_type = "Razer Firefly Hyperflux";
        break;

    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
        device_type = "Razer Goliathus";
        break;

    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
        device_type = "Razer Goliathus Extended";
        break;

    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
        device_type = "Razer Goliathus Chroma 3XL";
        break;

    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        device_type = "Razer Strider Chroma";
        break;

    case USB_DEVICE_ID_RAZER_CORE:
        device_type = "Razer Core";
        break;

    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        device_type = "Razer Core X Chroma";
        break;

    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
        device_type = "Razer Laptop Stand Chroma";
        break;

    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        device_type = "Razer Chroma Mug Holder";
        break;

    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
        device_type = "Razer Chroma HDK";
        break;

    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
        device_type = "Razer Base Station Chroma";
        break;

    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
        device_type = "Razer Base Station V2 Chroma";
        break;

    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
        device_type = "Razer Nommo Pro";
        break;

    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
        device_type = "Razer Nommo Chroma";
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
        device_type = "Razer Kraken Kitty Edition";
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
        device_type = "Razer Mouse Bungee V3 Chroma";
        break;

    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        device_type = "Razer Charging Pad Chroma";
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
        device_type = "Razer Mouse Dock";
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        device_type = "Razer Mouse Dock Pro";
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        device_type = "Razer Mouse Dock V2 Pro";
        break;

    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        device_type = "Razer Thunderbolt 4 Dock Chroma";
        break;

    case USB_DEVICE_ID_RAZER_RAPTOR_27:
        device_type = "Razer Raptor 27";
        break;

    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
        device_type = "Razer Raptor 27 (165Hz)";
        break;

    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        device_type = "Razer Chroma Addressable RGB Controller";
        break;

    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
        device_type = "Razer Laptop Stand Chroma V2";
        break;

    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
        device_type = "Lian Li O11 Dynamic - Razer Edition";
        break;

    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        device_type = "Razer Tomahawk ATX";
        break;

    default:
        device_type = "Unknown Device";
        break;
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
 * Spectrum effect mode is activated whenever the file is written to
 */
static ssize_t razer_attr_write_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        request = razer_chroma_standard_matrix_effect_spectrum();
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        request = razer_chroma_extended_matrix_effect_spectrum(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request = razer_chroma_extended_matrix_effect_spectrum(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        request = razer_chroma_extended_matrix_effect_spectrum(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        request = razer_chroma_extended_matrix_effect_spectrum(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0xFF;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        request = razer_chroma_extended_matrix_effect_spectrum(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "mode_reactive"
 *
 * Sets reactive mode when this file is written to. A speed byte and 3 RGB bytes should be written
 */
static ssize_t razer_attr_write_matrix_effect_reactive(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char speed;
    int err;

    if (count != 4) {
        dev_warn(dev, "razeraccessory: Reactive only accepts Speed, RGB (4byte)\n");
        return -EINVAL;
    }

    speed = (unsigned char)buf[0];

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        request = razer_chroma_extended_matrix_effect_reactive(VARSTORE, ZERO_LED, speed, (struct razer_rgb *)&buf[1]);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
        request = razer_chroma_standard_matrix_effect_reactive(speed, (struct razer_rgb*)&buf[1]);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "matrix_reactive_trigger"
 *
 * It triggers the mouse pad when written to
 */
static ssize_t razer_attr_write_matrix_reactive_trigger(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    struct razer_rgb rgb = {0};
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        // TODO: Fix reactive trigger for Goliathus
        request = razer_chroma_extended_matrix_effect_reactive(VARSTORE, ZERO_LED, 0, &rgb);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY:
        // TODO: Issue zeroed out razer_chroma_standard_matrix_effect_reactive report
        request = razer_chroma_misc_matrix_reactive_trigger();
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "mode_none"
 *
 * None effect mode is activated whenever the file is written to
 */
static ssize_t razer_attr_write_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        request = razer_chroma_standard_matrix_effect_none();
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        request = razer_chroma_extended_matrix_effect_none(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request = razer_chroma_extended_matrix_effect_none(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        request = razer_chroma_extended_matrix_effect_none(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        request = razer_chroma_extended_matrix_effect_none(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0xFF;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        request = razer_chroma_extended_matrix_effect_none(VARSTORE, ZERO_LED);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "mode_blinking"
 *
 * Blinking effect mode is activated whenever the file is written to with 3 bytes
 */
static ssize_t razer_attr_write_matrix_effect_blinking(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (count != 3) {
        dev_warn(dev, "razeraccessory: Blinking mode only accepts RGB (3byte)\n");
        return -EINVAL;
    }

    request = razer_chroma_standard_set_led_rgb(VARSTORE, BACKLIGHT_LED, (struct razer_rgb*)&buf[0]);
    request.transaction_id.id = 0x3F;

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    msleep(5);

    request = razer_chroma_standard_set_led_effect(VARSTORE, BACKLIGHT_LED, CLASSIC_EFFECT_BLINKING);
    request.transaction_id.id = 0x3F;

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "mode_custom"
 *
 * Sets the device to custom mode whenever the file is written to
 */
static ssize_t razer_attr_write_matrix_effect_custom(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        request = razer_chroma_standard_matrix_effect_custom_frame(NOSTORE);
        request.transaction_id.id = 0xFF;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        request = razer_chroma_extended_matrix_effect_custom_frame();
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request = razer_chroma_extended_matrix_effect_custom_frame();
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        request = razer_chroma_extended_matrix_effect_custom_frame();
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "mode_static"
 *
 * Static effect mode is activated whenever the file is written to with 3 bytes
 */
static ssize_t razer_attr_write_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (count != 3) {
        dev_warn(dev, "razeraccessory: Static mode only accepts RGB (3byte)\n");
        return -EINVAL;
    }

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        request = razer_chroma_standard_matrix_effect_static((struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        request = razer_chroma_extended_matrix_effect_static(VARSTORE, ZERO_LED, (struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request = razer_chroma_extended_matrix_effect_static(VARSTORE, ZERO_LED, (struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        /**
            * Mode switcher required after setting static color effect once and before setting a second time.
            * Similar to Naga Trinity?
            *
            * If the color is not set twice with the mode switch in-between, each subsequent
            * setting of the static effect actually sets the previous color...
            */
        request = razer_chroma_extended_matrix_effect_static(VARSTORE, ZERO_LED, (struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0x1F;

        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = get_razer_report(0x0f, 0x02, 0x06);
        request.arguments[0] = 0x00;
        request.arguments[1] = 0x00;
        request.arguments[2] = 0x08;
        request.arguments[3] = 0x00;
        request.arguments[4] = 0x00;
        request.arguments[5] = 0x00;
        request.transaction_id.id = 0x1F;

        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = razer_chroma_extended_matrix_effect_static(VARSTORE, ZERO_LED, (struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        /*
         * Mode switcher required after setting static color effect once and before setting a second time.
         * Similar to Naga Trinity?
         *
         * If the color is not set twice with the mode switch in-between, each subsequent
         * setting of the static effect actually sets the previous color...
         */
        request = razer_chroma_extended_matrix_effect_static(VARSTORE, ZERO_LED, (struct razer_rgb*) &buf[0]);
        request.transaction_id.id = 0xFF;

        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = get_razer_report(0x0f, 0x02, 0x06);
        request.arguments[2] = 0x08;
        request.transaction_id.id = 0x1F;

        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = razer_chroma_extended_matrix_effect_static(VARSTORE, ZERO_LED, (struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0xFF;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        request = razer_chroma_extended_matrix_effect_static(VARSTORE, ZERO_LED, (struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        break;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "mode_wave"
 *
 * When 1 is written (as a character, 0x31) the wave effect is displayed moving anti clockwise
 * if 2 is written (0x32) then the wave effect goes clockwise
 */
static ssize_t razer_attr_write_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char direction;
    int err;

    err = kstrtou8(buf, 0, &direction);
    if (err < 0)
        return err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        request = razer_chroma_standard_matrix_effect_wave(direction);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        request = razer_chroma_extended_matrix_effect_wave(VARSTORE, ZERO_LED, direction);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request = razer_chroma_extended_matrix_effect_wave(VARSTORE, ZERO_LED, direction);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        fallthrough;
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        // Direction values are flipped compared to other devices
        direction ^= ((1<<0) | (1<<1));
        request = razer_chroma_extended_matrix_effect_wave(VARSTORE, ZERO_LED, direction);

        if (device->usb_dev->descriptor.idProduct == USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO) {
            request.transaction_id.id = 0xFF;
        } else {
            request.transaction_id.id = 0x1F;
        }

        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        // Direction values are flipped like prior mouse dock pro
        direction ^= ((1<<0) | (1<<1));
        request = razer_chroma_extended_matrix_effect_wave(VARSTORE, ZERO_LED, direction);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "mode_breath"
 *
 * Breathing effect mode is activated whenever the file is written to with 1, 3, or 6 bytes
 */
static ssize_t razer_attr_write_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        switch(count) {
        case 3: // Single colour mode
            request = razer_chroma_extended_matrix_effect_breathing_single(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0]);
            break;

        case 6: // Dual colour mode
            request = razer_chroma_extended_matrix_effect_breathing_dual(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0], (struct razer_rgb *)&buf[3]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_extended_matrix_effect_breathing_random(VARSTORE, ZERO_LED);
            break;
        }
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        switch(count) {
        case 3: // Single colour mode
            request = razer_chroma_extended_matrix_effect_breathing_single(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0]);
            break;

        case 6: // Dual colour mode
            request = razer_chroma_extended_matrix_effect_breathing_dual(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0], (struct razer_rgb *)&buf[3]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_extended_matrix_effect_breathing_random(VARSTORE, ZERO_LED);
            break;
        }
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        switch(count) {
        case 3: // Single colour mode
            request = razer_chroma_extended_matrix_effect_breathing_single(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0]);
            break;

        case 6: // Dual colour mode
            request = razer_chroma_extended_matrix_effect_breathing_dual(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0], (struct razer_rgb *)&buf[3]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_extended_matrix_effect_breathing_random(VARSTORE, ZERO_LED);
            break;
        }
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        // Must be in normal mode for hardware effects
        err = razer_set_device_mode(device, 0x00, 0x00);
        if (err)
            return err;
        switch(count) {
        case 3: // Single colour mode
            request = razer_chroma_extended_matrix_effect_breathing_single(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0]);
            break;

        case 6: // Dual colour mode
            request = razer_chroma_extended_matrix_effect_breathing_dual(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0], (struct razer_rgb *)&buf[3]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_extended_matrix_effect_breathing_random(VARSTORE, ZERO_LED);
            break;
        }
        request.transaction_id.id = 0xFF;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        switch(count) {
        case 3: // Single colour mode
            request = razer_chroma_extended_matrix_effect_breathing_single(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0]);
            break;

        case 6: // Dual colour mode
            request = razer_chroma_extended_matrix_effect_breathing_dual(VARSTORE, ZERO_LED, (struct razer_rgb *)&buf[0], (struct razer_rgb *)&buf[3]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_extended_matrix_effect_breathing_random(VARSTORE, ZERO_LED);
            break;
        }
        request.transaction_id.id = 0xFF;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        switch(count) {
        case 3: // Single colour mode
            request = razer_chroma_standard_matrix_effect_breathing_single((struct razer_rgb*)&buf[0]);
            break;

        case 6: // Dual colour mode
            request = razer_chroma_standard_matrix_effect_breathing_dual((struct razer_rgb*)&buf[0], (struct razer_rgb*)&buf[3]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_standard_matrix_effect_breathing_random();
            break;
        }
        request.transaction_id.id = 0x3F;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_matrix_effect_starlight(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char speed = 0;
    int err;

    if (count != 1 && count != 4 && count != 7) {
        dev_warn(dev, "razeraccessory: Starlight accepts only 1, 4 or 7 bytes input (speed, [RGB], [RGB])\n");
        return -EINVAL;
    }
    speed = buf[0];

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        switch(count) {
        case 4: // Single colour mode
            request = razer_chroma_extended_matrix_effect_starlight_single(VARSTORE, ZERO_LED, speed, (struct razer_rgb *)&buf[1]);
            break;

        case 7: // Dual colour mode
            request = razer_chroma_extended_matrix_effect_starlight_dual(VARSTORE, ZERO_LED, speed, (struct razer_rgb *)&buf[1], (struct razer_rgb *)&buf[4]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_extended_matrix_effect_starlight_random(VARSTORE, ZERO_LED, speed);
            break;
        }
        request.transaction_id.id = 0x1F;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "matrix_custom_frame"
 *
 * Format
 * ROW_ID START_COL STOP_COL RGB...
 */
static ssize_t razer_attr_write_matrix_custom_frame(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    size_t offset = 0;
    unsigned char row_id, start_col, stop_col;
    size_t row_length;
    int err;

    while(offset < count) {
        if(offset + 3 > count) {
            dev_err(dev, "razeraccessory: Wrong Amount of data provided: Should be ROW_ID, START_COL, STOP_COL, N_RGB\n");
            return -EINVAL;
        }

        row_id = buf[offset++];
        start_col = buf[offset++];
        stop_col = buf[offset++];

        // Validate parameters
        if(start_col > stop_col) {
            dev_err(dev, "razeraccessory: Start column (%u) is greater than end column (%u)\n", start_col, stop_col);
            return -EINVAL;
        }

        row_length = ((stop_col + 1) - start_col) * 3;

        if(count < offset + row_length) {
            dev_err(dev, "razeraccessory: Not enough RGB to fill row (expecting %lu bytes of RGB data, got %lu)\n", row_length, (count - 3));
            return -EINVAL;
        }

        // dev_info(dev, "razeraccessory: Row ID: %u, Start: %u, Stop: %u, row length: %lu\n", row_id, start_col, stop_col, row_length);

        switch (device->usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_CORE:
            request = razer_chroma_standard_matrix_set_custom_frame(row_id, start_col, stop_col, (unsigned char*)&buf[offset]);
            request.transaction_id.id = 0xFF;
            break;

        case USB_DEVICE_ID_RAZER_FIREFLY:
        case USB_DEVICE_ID_RAZER_CHROMA_MUG:
            request = razer_chroma_misc_one_row_set_custom_frame(start_col, stop_col, (unsigned char*)&buf[offset]);
            request.transaction_id.id = 0xFF;
            break;

        case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
        case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        case USB_DEVICE_ID_RAZER_CHROMA_HDK:
        case USB_DEVICE_ID_RAZER_CHROMA_BASE:
        case USB_DEVICE_ID_RAZER_NOMMO_PRO:
        case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
            request = razer_chroma_extended_matrix_set_custom_frame(row_id, start_col, stop_col, (unsigned char*)&buf[offset]);
            request.transaction_id.id = 0x3F;
            break;

        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
        case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
        case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
        case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        case USB_DEVICE_ID_RAZER_RAPTOR_27:
        case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
        case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
        case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
        case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
            request = razer_chroma_extended_matrix_set_custom_frame2(row_id, start_col, stop_col, (unsigned char*)&buf[offset], 0);
            request.transaction_id.id = 0x1F;
            break;

        case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
            // Must be in driver mode for custom effects
            err = razer_set_device_mode(device, 0x03, 0x00);
            if (err)
                return err;
            request = razer_chroma_extended_matrix_set_custom_frame2(row_id, start_col, stop_col, (unsigned char*)&buf[offset], 0);
            request.transaction_id.id = 0x1F;
            break;

        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
            // Must be in driver mode for custom effects
            err = razer_set_device_mode(device, 0x03, 0x00);
            if (err)
                return err;
            request = razer_chroma_extended_matrix_set_custom_frame2(row_id, start_col, stop_col, (unsigned char*)&buf[offset], 0);
            request.transaction_id.id = 0xFF;
            break;

        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
            request = razer_chroma_extended_matrix_set_custom_frame2(row_id, start_col, stop_col, (unsigned char*)&buf[offset], 0);
            request.transaction_id.id = 0xFF;
            break;

        case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
            mutex_lock(&device->lock);
            err = razer_send_argb_msg(device->hdev, row_id, (stop_col - start_col) + 1, (unsigned char*)&buf[offset]);
            mutex_unlock(&device->lock);
            if (err)
                return err;
            return count;

        default:
            dev_warn(dev, "razeraccessory: Unknown device\n");
            return -EINVAL;
        }

        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        // *3 as its 3 bytes per col (RGB)
        offset += row_length;
    }

    return count;
}

/**
 * Read device file "serial", doesn't have a proper one so one is generated
 *
 * Returns a string
 */
static ssize_t razer_attr_read_device_serial(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    char serial_string[51];
    int err;

    request = razer_chroma_standard_get_serial();

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        strscpy(serial_string, device->serial, sizeof(serial_string));
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        request.transaction_id.id = 0xFF;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;
        memcpy(serial_string, response.arguments, 22);
        serial_string[22] = '\0';
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request.transaction_id.id = 0x1F;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;
        memcpy(serial_string, response.arguments, 22);
        serial_string[22] = '\0';
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    return sysfs_emit(buf, "%s\n", serial_string);
}

/**
 * Read device file "get_firmware_version"
 *
 * Returns a string
 */
static ssize_t razer_attr_read_firmware_version(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_standard_get_firmware_version();

    switch(device->usb_pid) {
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "v%u.%u\n", response.arguments[0], response.arguments[1]);
}

/**
 * Write device file "device_mode"
 */
static ssize_t razer_attr_write_device_mode(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (count != 2) {
        dev_warn(dev, "razeraccessory: Device mode only takes 2 bytes.\n");
        return -EINVAL;
    }

    request = razer_chroma_standard_set_device_mode(buf[0], buf[1]);

    switch(device->usb_pid) {
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_is_mug_present(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = get_razer_report(0x02, 0x81, 0x02);
    request.transaction_id.id = 0xFF;

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%u\n", response.arguments[1]);
}

/**
 * Read device file "device_mode"
 *
 * Returns a string
 */
static ssize_t razer_attr_read_device_mode(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_standard_get_device_mode();

    switch(device->usb_pid) {
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    buf[0] = response.arguments[0];
    buf[1] = response.arguments[1];

    return 2;
}

/**
 * Write device file "set_brightness"
 *
 * Sets the brightness to the ASCII number written to this file.
 */
static ssize_t razer_attr_write_matrix_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char brightness = 0;
    int err;

    if (count < 1) {
        dev_warn(dev, "razeraccessory: Brightness takes an ascii number\n");
        return -EINVAL;
    }

    err = kstrtou8(buf, 0, &brightness);
    if (err < 0)
        return err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
        request = razer_chroma_extended_matrix_brightness(VARSTORE, ZERO_LED, brightness);
        request.transaction_id.id = 0x3F;
        device->saved_brightness = brightness;
        break;

    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request = razer_chroma_extended_matrix_brightness(VARSTORE, ZERO_LED, brightness);
        request.transaction_id.id = 0x1F;
        device->saved_brightness = brightness;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        request = razer_chroma_extended_matrix_brightness(VARSTORE, ZERO_LED, brightness);
        request.transaction_id.id = 0xFF;
        device->saved_brightness = brightness;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        request = razer_chroma_standard_set_led_brightness(VARSTORE, BACKLIGHT_LED, brightness);
        request.transaction_id.id = 0xFF;
        break;

    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
        request = razer_chroma_extended_matrix_brightness(VARSTORE, ZERO_LED, brightness);
        request.transaction_id.id = 0x3F;
        break;

    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        /* Set the brightness for all channels to the requested value */
        request = razer_chroma_extended_matrix_brightness(VARSTORE, ARGB_CH_1_LED, brightness);
        request.transaction_id.id = 0x3F;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = razer_chroma_extended_matrix_brightness(VARSTORE, ARGB_CH_2_LED, brightness);
        request.transaction_id.id = 0x3F;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = razer_chroma_extended_matrix_brightness(VARSTORE, ARGB_CH_3_LED, brightness);
        request.transaction_id.id = 0x3F;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = razer_chroma_extended_matrix_brightness(VARSTORE, ARGB_CH_4_LED, brightness);
        request.transaction_id.id = 0x3F;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = razer_chroma_extended_matrix_brightness(VARSTORE, ARGB_CH_5_LED, brightness);
        request.transaction_id.id = 0x3F;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;

        request = razer_chroma_extended_matrix_brightness(VARSTORE, ARGB_CH_6_LED, brightness);
        request.transaction_id.id = 0x3F;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Read device file "set_brightness"
 *
 * Returns brightness or -1 if the initial brightness is not known
 */
static ssize_t razer_attr_read_matrix_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report response = {0};
    struct razer_report request = {0};
    unsigned char brightness = 0;
    size_t sum = 0;
    size_t i;
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
        brightness = device->saved_brightness;
        break;

    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        /* Get the average brightness of all channels */
        for (i = ARGB_CH_1_LED; i <= ARGB_CH_6_LED; i++) {
            request = razer_chroma_extended_matrix_get_brightness(VARSTORE, i);
            request.transaction_id.id = 0x3F;
            err = razer_send_payload(device, &request, &response);
            if (err)
                return err;
            sum += response.arguments[2];
        }
        brightness = sum / 6;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        request = razer_chroma_extended_matrix_get_brightness(VARSTORE, DOCKED_LED);
        request.transaction_id.id = 0xFF;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;
        brightness = response.arguments[2];
        break;

    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        request = razer_chroma_standard_get_led_brightness(VARSTORE, BACKLIGHT_LED);
        request.transaction_id.id = 0xFF;
        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;
        brightness = response.arguments[2];
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    return sysfs_emit(buf, "%d\n", brightness);
}

/**
 * Write charge brightness device files
 *
 * Sets the brightness to the ASCII number written to this file.
 */
static ssize_t razer_attr_write_set_charge_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, int led)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char brightness = 0;
    int err;

    if (count < 1) {
        dev_warn(dev, "razeraccessory: Brightness takes an ascii number\n");
        return -EINVAL;
    }

    err = kstrtou8(buf, 0, &brightness);
    if (err < 0)
        return err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        request = razer_chroma_extended_matrix_brightness(VARSTORE, led, brightness);
        request.transaction_id.id = 0x1F;
        device->saved_brightness = brightness;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        request = razer_chroma_extended_matrix_brightness(VARSTORE, led, brightness);
        request.transaction_id.id = 0xFF;
        device->saved_brightness = brightness;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Read charge brightness device files
 *
 * Returns brightness or -1 if the initial brightness is not known
 */
static ssize_t razer_attr_read_set_charge_brightness(struct device *dev, struct device_attribute *attr, char *buf, int led)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned char brightness = 0;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        brightness = device->saved_brightness;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    return sysfs_emit(buf, "%d\n", brightness);
}

/**
 * Read device file "charging_led_brightness"
 */
static ssize_t razer_attr_read_charging_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_set_charge_brightness(dev, attr, buf, CHARGING_LED);
}

/**
 * Write device file "charging_led_brightness"
 */
static ssize_t razer_attr_write_charging_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_set_charge_brightness(dev, attr, buf, count, CHARGING_LED);
}

/**
 * Read device file "fast_charging_led_brightness"
 */
static ssize_t razer_attr_read_fast_charging_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_set_charge_brightness(dev, attr, buf, FAST_CHARGING_LED);
}

/**
 * Write device file "fast_charging_led_brightness"
 */
static ssize_t razer_attr_write_fast_charging_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_set_charge_brightness(dev, attr, buf, count, FAST_CHARGING_LED);
}

/**
 * Read device file "fully_charged_led_brightness"
 */
static ssize_t razer_attr_read_fully_charged_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_set_charge_brightness(dev, attr, buf, FULLY_CHARGED_LED);
}

/**
 * Write device file "fully_charged_led_brightness"
 */
static ssize_t razer_attr_write_fully_charged_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_set_charge_brightness(dev, attr, buf, count, FULLY_CHARGED_LED);
}

/**
 * Write device file "mode_spectrum"
 *
 * Spectrum effect mode is activated whenever the file is written to
 */
static ssize_t razer_attr_write_charge_mode_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, int led)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        request = razer_chroma_extended_matrix_effect_spectrum(VARSTORE, led);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        request = razer_chroma_extended_matrix_effect_spectrum(VARSTORE, led);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "charging_mode_spectrum"
 */
static ssize_t razer_attr_write_charging_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_charge_mode_spectrum(dev, attr, buf, count, CHARGING_LED);
}

/**
 * Write device file "fast_charging_mode_spectrum"
 */
static ssize_t razer_attr_write_fast_charging_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_charge_mode_spectrum(dev, attr, buf, count, FAST_CHARGING_LED);
}

/**
 * Write device file "fully_charged_mode_spectrum"
 */
static ssize_t razer_attr_write_fully_charged_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_charge_mode_spectrum(dev, attr, buf, count, FULLY_CHARGED_LED);
}

static ssize_t razer_attr_write_matrix_effect_none_common(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, int led)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        request = razer_chroma_extended_matrix_effect_none(VARSTORE, led);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        request = razer_chroma_extended_matrix_effect_none(VARSTORE, led);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "charging_mode_none"
 */
static ssize_t razer_attr_write_charging_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_none_common(dev, attr, buf, count, CHARGING_LED);
}

/**
 * Write device file "fast_charging_mode_none"
 */
static ssize_t razer_attr_write_fast_charging_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_none_common(dev, attr, buf, count, FAST_CHARGING_LED);
}

/**
 * Write device file "fully_charged_mode_none"
 */
static ssize_t razer_attr_write_fully_charged_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_none_common(dev, attr, buf, count, FULLY_CHARGED_LED);
}

static ssize_t razer_attr_write_matrix_effect_static_common(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, int led)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (count != 3) {
        dev_warn(dev, "razeraccessory: Static mode only accepts RGB (3byte)\n");
        return -EINVAL;
    }

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        request = razer_chroma_extended_matrix_effect_static(VARSTORE, led, (struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        request = razer_chroma_extended_matrix_effect_static(VARSTORE, led, (struct razer_rgb*) & buf[0]);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "charging_mode_static"
 */
static ssize_t razer_attr_write_charging_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_static_common(dev, attr, buf, count, CHARGING_LED);
}

/**
 * Write device file "fast_charging_mode_static"
 */
static ssize_t razer_attr_write_fast_charging_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_static_common(dev, attr, buf, count, FAST_CHARGING_LED);
}

/**
 * Write device file "fully_charged_mode_static"
 */
static ssize_t razer_attr_write_fully_charged_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_static_common(dev, attr, buf, count, FULLY_CHARGED_LED);
}

static ssize_t razer_attr_write_matrix_effect_wave_common(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, int led)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char direction;
    int err;

    err = kstrtou8(buf, 0, &direction);
    if (err < 0)
        return err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        // Direction values are flipped compared to other devices
        direction ^= ((1<<0) | (1<<1));
        request = razer_chroma_extended_matrix_effect_wave(VARSTORE, led, direction);
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        // Direction values are flipped compared to other devices
        direction ^= ((1<<0) | (1<<1));
        request = razer_chroma_extended_matrix_effect_wave(VARSTORE, led, direction);
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "charging_mode_wave"
 */
static ssize_t razer_attr_write_charging_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_wave_common(dev, attr, buf, count, CHARGING_LED);
}

/**
 * Write device file "fast_charging_mode_wave"
 */
static ssize_t razer_attr_write_fast_charging_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_wave_common(dev, attr, buf, count, FAST_CHARGING_LED);
}

/**
 * Write device file "fully_charged_mode_wave"
 */
static ssize_t razer_attr_write_fully_charged_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_wave_common(dev, attr, buf, count, FULLY_CHARGED_LED);
}

static ssize_t razer_attr_write_matrix_effect_breath_common(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, int led)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    switch (device->usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        switch(count) {
        case 3: // Single colour mode
            request = razer_chroma_extended_matrix_effect_breathing_single(VARSTORE, led, (struct razer_rgb *)&buf[0]);
            break;

        case 6: // Dual colour mode
            request = razer_chroma_extended_matrix_effect_breathing_dual(VARSTORE, led, (struct razer_rgb *)&buf[0], (struct razer_rgb *)&buf[3]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_extended_matrix_effect_breathing_random(VARSTORE, led);
            break;
        }
        request.transaction_id.id = 0x1F;
        break;

    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        switch(count) {
        case 3: // Single colour mode
            request = razer_chroma_extended_matrix_effect_breathing_single(VARSTORE, led, (struct razer_rgb *)&buf[0]);
            break;

        case 6: // Dual colour mode
            request = razer_chroma_extended_matrix_effect_breathing_dual(VARSTORE, led, (struct razer_rgb *)&buf[0], (struct razer_rgb *)&buf[3]);
            break;

        default: // "Random" colour mode
            request = razer_chroma_extended_matrix_effect_breathing_random(VARSTORE, led);
            break;
        }
        request.transaction_id.id = 0xFF;
        break;

    default:
        dev_warn(dev, "razeraccessory: Unknown device\n");
        return -EINVAL;
    }

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Write device file "charging_mode_breath"
 */
static ssize_t razer_attr_write_charging_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_breath_common(dev, attr, buf, count, CHARGING_LED);
}

/**
 * Write device file "fast_charging_mode_breath"
 */
static ssize_t razer_attr_write_fast_charging_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_breath_common(dev, attr, buf, count, FAST_CHARGING_LED);
}

/**
 * Write device file "fully_charged_mode_breath"
 */
static ssize_t razer_attr_write_fully_charged_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_matrix_effect_breath_common(dev, attr, buf, count, FULLY_CHARGED_LED);
}

/**
 * Sets the brightness to the ASCII number
 */
static ssize_t razer_attr_write_channel_led_brightness(unsigned char led, struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char brightness = 0;
    int err;

    if (count < 1) {
        dev_warn(dev, "razeraccessory: Brightness takes an ascii number\n");
        return -EINVAL;
    }

    err = kstrtou8(buf, 0, &brightness);
    if (err < 0)
        return err;

    request = razer_chroma_extended_matrix_brightness(VARSTORE, led, brightness);
    request.transaction_id.id = 0x3F;

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_channel1_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_led_brightness(ARGB_CH_1_LED, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel2_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_led_brightness(ARGB_CH_2_LED, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel3_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_led_brightness(ARGB_CH_3_LED, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel4_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_led_brightness(ARGB_CH_4_LED, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel5_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_led_brightness(ARGB_CH_5_LED, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel6_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_led_brightness(ARGB_CH_6_LED, dev, attr, buf, count);
}

/**
 * Read device file "channelX_size"
 */
static ssize_t razer_attr_read_channel_size(unsigned int channel, struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = get_razer_report(0x0f, 0x88, 0x0d);
    request.transaction_id.id = 0x1F;
    request.arguments[0] = 0x06;

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", response.arguments[channel * 2]);
}

static ssize_t razer_attr_read_channel1_size(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_size(1, dev, attr, buf);
}

static ssize_t razer_attr_read_channel2_size(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_size(2, dev, attr, buf);
}

static ssize_t razer_attr_read_channel3_size(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_size(3, dev, attr, buf);
}

static ssize_t razer_attr_read_channel4_size(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_size(4, dev, attr, buf);
}

static ssize_t razer_attr_read_channel5_size(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_size(5, dev, attr, buf);
}

static ssize_t razer_attr_read_channel6_size(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_size(6, dev, attr, buf);
}

/**
 * Write device file "channelX_size"
 */
static ssize_t razer_attr_write_channel_size(unsigned int channel, struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_report request = {0};
    struct razer_report response = {0};
    struct razer_accessory_device *device;
    unsigned char sz;
    int err;

    if (count < 1) {
        dev_warn(dev, "razeraccessory: Size takes an ascii number\n");
        return -EINVAL;
    }

    device = dev_get_drvdata(dev);

    /* Get existing sizes */
    request = get_razer_report(0x0f, 0x88, 0x0d);
    request.transaction_id.id = 0x1F;
    request.arguments[0] = 0x06;

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    /* Set new sizes */
    err = kstrtou8(buf, 0, &sz);
    if (err < 0)
        return err;

    request = get_razer_report(0x0f, 0x08, 0x0d);
    request.transaction_id.id = 0xFF;
    request.arguments[0] = 0x06;
    request.arguments[1] = 0x01;
    request.arguments[2] = channel == 1 ? sz : response.arguments[2];
    request.arguments[3] = 0x02;
    request.arguments[4] = channel == 2 ? sz : response.arguments[4];
    request.arguments[5] = 0x03;
    request.arguments[6] = channel == 3 ? sz : response.arguments[6];
    request.arguments[7] = 0x04;
    request.arguments[8] = channel == 4 ? sz : response.arguments[8];
    request.arguments[9] = 0x05;
    request.arguments[10] = channel == 5 ? sz : response.arguments[10];
    request.arguments[11] = 0x06;
    request.arguments[12] = channel == 6 ? sz : response.arguments[12];

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_channel1_size(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_size(1, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel2_size(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_size(2, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel3_size(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_size(3, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel4_size(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_size(4, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel5_size(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_size(5, dev, attr, buf, count);
}

static ssize_t razer_attr_write_channel6_size(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_channel_size(6, dev, attr, buf, count);
}

static ssize_t razer_attr_write_reset_channels(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);

    /* Get existing sizes */
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned int i;
    int err;

    for (i = 0; i < 6; i++) {
        request = get_razer_report(0x0f, 0x04, 0x03);
        request.transaction_id.id = 0x1F;
        request.arguments[0] = 0x01;
        request.arguments[1] = ARGB_CH_1_LED + i;
        request.arguments[2] = 0xff;

        err = razer_send_payload(device, &request, &response);
        if (err)
            return err;
    }

    request = get_razer_report(0x00, 0xb7, 0x01);
    request.transaction_id.id = 0x1F;
    request.arguments[0] = 0x00;
    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    request = get_razer_report(0x00, 0x36, 0x01);
    request.transaction_id.id = 0x1F;
    request.arguments[0] = 0x01;
    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

/**
 * Read device file "channelX_led_brightness"
 *
 * Returns brightness or -1 if the initial brightness is not known
 */
static ssize_t razer_attr_read_channel_led_brightness(unsigned char led, struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char brightness = 0;
    int err;

    request = razer_chroma_extended_matrix_get_brightness(VARSTORE, led);
    request.transaction_id.id = 0x3F;

    err = razer_send_payload(device, &request, &response);
    if (err)
        return err;
    brightness = response.arguments[2];

    return sysfs_emit(buf, "%d\n", brightness);
}

static ssize_t razer_attr_read_channel1_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_led_brightness(ARGB_CH_1_LED, dev, attr, buf);
}

static ssize_t razer_attr_read_channel2_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_led_brightness(ARGB_CH_2_LED, dev, attr, buf);
}

static ssize_t razer_attr_read_channel3_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_led_brightness(ARGB_CH_3_LED, dev, attr, buf);
}

static ssize_t razer_attr_read_channel4_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_led_brightness(ARGB_CH_4_LED, dev, attr, buf);
}

static ssize_t razer_attr_read_channel5_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_led_brightness(ARGB_CH_5_LED, dev, attr, buf);
}

static ssize_t razer_attr_read_channel6_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_channel_led_brightness(ARGB_CH_6_LED, dev, attr, buf);
}

static ssize_t razer_attr_write_mouse_dpi(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned short dpi_x;
    unsigned short dpi_y;
    int err;

    if (count != 2 && count != 4) {
        printk(KERN_WARNING "razeraccessory: DPI requires 2 bytes or 4 bytes\n");
        return -EINVAL;
    }

    dpi_x = (buf[0] << 8) | (buf[1] & 0xFF);
    dpi_y = dpi_x;

    if (count == 4)
        dpi_y = (buf[2] << 8) | (buf[3] & 0xFF);

    request = razer_chroma_misc_set_dpi_xy(VARSTORE, dpi_x, dpi_y);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_dpi(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned short dpi_x, dpi_y;
    int err;

    request = razer_chroma_misc_get_dpi_xy(VARSTORE);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    razer_parse_dpi_xy(&response, &dpi_x, &dpi_y);
    return sysfs_emit(buf, "%u:%u\n", dpi_x, dpi_y);
}

static ssize_t razer_attr_write_mouse_dpi_stages(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned short dpi[2 * RAZER_ACCESSORY_MOUSE_MAX_DPI_STAGES] = {0};
    unsigned char stages_count = 0;
    unsigned char active_stage;
    size_t remaining = count;
    int err;

    if (remaining < 5) {
        printk(KERN_ALERT "razeraccessory: At least one DPI stage expected\n");
        return -EINVAL;
    }

    active_stage = buf[0];
    remaining--;
    buf++;

    if (active_stage < 1) {
        printk(KERN_ALERT "razeraccessory: Invalid active DPI stage: %u < 1\n", active_stage);
        return -EINVAL;
    }

    while (stages_count < RAZER_ACCESSORY_MOUSE_MAX_DPI_STAGES && remaining >= 4) {
        dpi[stages_count * 2] = (buf[0] << 8) | (buf[1] & 0xFF);
        dpi[stages_count * 2 + 1] = (buf[2] << 8) | (buf[3] & 0xFF);
        stages_count += 1;
        buf += 4;
        remaining -= 4;
    }

    if (active_stage > stages_count) {
        printk(KERN_ALERT "razeraccessory: Invalid active DPI stage: %u > %u\n", active_stage, stages_count);
        return -EINVAL;
    }

    request = razer_chroma_misc_set_dpi_stages(VARSTORE, stages_count, active_stage, dpi);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_dpi_stages(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_dpi_stages(VARSTORE);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return razer_parse_dpi_stages(&response, buf, RAZER_ACCESSORY_MOUSE_MAX_DPI_STAGES);
}

static unsigned short razer_dock_parse_poll_rate_plain(struct razer_report *response)
{
    switch (response->arguments[0]) {
    case 0x01:
        return 1000;
    case 0x02:
        return 500;
    case 0x08:
        return 125;
    default:
        return 0;
    }
}

/*
 * Docked mice differ in which poll-rate command family they accept: the
 * Basilisk V3 Pro takes the hyperpolling commands (0xC0/0x40), the Naga V2
 * Pro only the plain ones (0x85/0x05). The hyperpolling form is tried first
 * and the plain form used when the mouse reports it unsupported.
 */
static ssize_t razer_attr_read_mouse_poll_rate(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_polling_rate2();
    err = razer_dock_send_mouse_payload_ext(device, &request, &response, true);
    if (!err)
        return sysfs_emit(buf, "%d\n", razer_parse_poll_rate_hyperpolling(&response));
    if (err != -ENOTSUPP)
        return err;

    request = razer_chroma_misc_get_polling_rate();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", razer_dock_parse_poll_rate_plain(&response));
}

static ssize_t razer_attr_write_mouse_poll_rate(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned short polling_rate;
    int err;

    err = kstrtou16(buf, 0, &polling_rate);
    if (err < 0)
        return err;

    /* Apply the polling rate to the live slot. */
    request = razer_chroma_misc_set_polling_rate2(polling_rate, 0x00);
    /* Reject rates that the command encoder silently substitutes with 500 Hz. */
    if (razer_parse_poll_rate_hyperpolling(&request) != polling_rate)
        return -EINVAL;
    err = razer_dock_send_mouse_payload_ext(device, &request, &response, true);
    if (!err)
        return count;
    if (err != -ENOTSUPP)
        return err;

    request = razer_chroma_misc_set_polling_rate(polling_rate);
    if (razer_dock_parse_poll_rate_plain(&request) != polling_rate)
        return -ENOTSUPP;
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_get_battery(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_battery_level();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", razer_parse_battery_level(&response));
}

static ssize_t razer_attr_read_mouse_is_charging(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_charging_status();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", razer_parse_charging_status(&response));
}

static ssize_t razer_attr_read_mouse_scroll_mode(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_scroll_mode();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", razer_parse_scroll_arg(&response));
}

static ssize_t razer_attr_write_mouse_scroll_mode(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned int scroll_mode;
    int err;

    if (kstrtouint(buf, 0, &scroll_mode) < 0 || scroll_mode > 1)
        return -EINVAL;

    request = razer_chroma_misc_set_scroll_mode(scroll_mode);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_scroll_acceleration(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_scroll_acceleration();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", razer_parse_scroll_arg(&response));
}

static ssize_t razer_attr_write_mouse_scroll_acceleration(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    bool acceleration;
    int err;

    if (kstrtobool(buf, &acceleration) < 0)
        return -EINVAL;

    request = razer_chroma_misc_set_scroll_acceleration(acceleration);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_scroll_smart_reel(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_scroll_smart_reel();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", razer_parse_scroll_arg(&response));
}

static ssize_t razer_attr_write_mouse_scroll_smart_reel(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    bool smart_reel;
    int err;

    if (kstrtobool(buf, &smart_reel) < 0)
        return -EINVAL;

    request = razer_chroma_misc_set_scroll_smart_reel(smart_reel);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_device_idle_time(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_idle_time();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%u\n", razer_parse_idle_time(&response));
}

static ssize_t razer_attr_write_mouse_device_idle_time(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned short idle_time = (unsigned short)simple_strtoul(buf, NULL, 10);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_set_idle_time(idle_time);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_charge_low_threshold(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_get_low_battery_threshold();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", razer_parse_low_battery_threshold(&response));
}

static ssize_t razer_attr_write_mouse_charge_low_threshold(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned char threshold = (unsigned char)simple_strtoul(buf, NULL, 10);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_misc_set_low_battery_threshold(threshold);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_charge_effect(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (count != 1) {
        dev_warn(dev, "razeraccessory: Incorrect number of bytes for setting the charging effect\n");
        return -EINVAL;
    }

    request = razer_chroma_misc_set_dock_charge_type(buf[0]);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_charge_colour(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (count != 3) {
        dev_warn(dev, "razeraccessory: Charging colour mode only accepts RGB (3byte)\n");
        return -EINVAL;
    }

    // First enable static charging effect
    request = razer_chroma_misc_set_dock_charge_type(0x01);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    request = razer_chroma_standard_set_led_rgb(NOSTORE, BATTERY_LED, (struct razer_rgb*)&buf[0]);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_led_brightness(struct device *dev, struct device_attribute *attr, char *buf, unsigned char led_id)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_extended_matrix_get_brightness(VARSTORE, led_id);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", response.arguments[2]);
}

static ssize_t razer_attr_write_mouse_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, unsigned char led_id)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned char brightness = (unsigned char)simple_strtoul(buf, NULL, 10);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_extended_matrix_brightness(VARSTORE, led_id, brightness);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_read_mouse_logo_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_mouse_led_brightness(dev, attr, buf, LOGO_LED);
}

static ssize_t razer_attr_write_mouse_logo_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_led_brightness(dev, attr, buf, count, LOGO_LED);
}

static ssize_t razer_attr_read_mouse_scroll_led_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    return razer_attr_read_mouse_led_brightness(dev, attr, buf, SCROLL_WHEEL_LED);
}

static ssize_t razer_attr_write_mouse_scroll_led_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_led_brightness(dev, attr, buf, count, SCROLL_WHEEL_LED);
}

static ssize_t razer_attr_write_mouse_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, unsigned char led_id)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned char direction = (unsigned char)simple_strtoul(buf, NULL, 10);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_extended_matrix_effect_wave(VARSTORE, led_id, direction);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, unsigned char led_id)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (count != 3) {
        printk(KERN_WARNING "razeraccessory: Static mode only accepts RGB (3byte)\n");
        return -EINVAL;
    }

    request = razer_chroma_extended_matrix_effect_static(VARSTORE, led_id, (struct razer_rgb*)&buf[0]);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, unsigned char led_id)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_extended_matrix_effect_spectrum(VARSTORE, led_id);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, unsigned char led_id)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_extended_matrix_effect_none(VARSTORE, led_id);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, unsigned char led_id)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    switch (count) {
    case 3:
        request = razer_chroma_extended_matrix_effect_breathing_single(VARSTORE, led_id, (struct razer_rgb*)&buf[0]);
        break;
    case 6:
        request = razer_chroma_extended_matrix_effect_breathing_dual(VARSTORE, led_id, (struct razer_rgb*)&buf[0], (struct razer_rgb*)&buf[3]);
        break;
    default:
        request = razer_chroma_extended_matrix_effect_breathing_random(VARSTORE, led_id);
        break;
    }

    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_matrix_effect_reactive(struct device *dev, struct device_attribute *attr, const char *buf, size_t count, unsigned char led_id)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char speed;
    int err;

    if (count != 4) {
        dev_warn(dev, "razeraccessory: Reactive only accepts Speed, RGB (4byte)\n");
        return -EINVAL;
    }

    speed = (unsigned char)buf[0];
    request = razer_chroma_extended_matrix_effect_reactive(VARSTORE, led_id, speed, (struct razer_rgb*)&buf[1]);

    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_logo_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_wave(dev, attr, buf, count, LOGO_LED);
}

static ssize_t razer_attr_write_mouse_logo_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_static(dev, attr, buf, count, LOGO_LED);
}

static ssize_t razer_attr_write_mouse_logo_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_spectrum(dev, attr, buf, count, LOGO_LED);
}

static ssize_t razer_attr_write_mouse_logo_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_none(dev, attr, buf, count, LOGO_LED);
}

static ssize_t razer_attr_write_mouse_logo_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_breath(dev, attr, buf, count, LOGO_LED);
}

static ssize_t razer_attr_write_mouse_logo_matrix_effect_reactive(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_reactive(dev, attr, buf, count, LOGO_LED);
}

static ssize_t razer_attr_write_mouse_scroll_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_wave(dev, attr, buf, count, SCROLL_WHEEL_LED);
}

static ssize_t razer_attr_write_mouse_scroll_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_static(dev, attr, buf, count, SCROLL_WHEEL_LED);
}

static ssize_t razer_attr_write_mouse_scroll_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_spectrum(dev, attr, buf, count, SCROLL_WHEEL_LED);
}

static ssize_t razer_attr_write_mouse_scroll_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_none(dev, attr, buf, count, SCROLL_WHEEL_LED);
}

static ssize_t razer_attr_write_mouse_scroll_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_breath(dev, attr, buf, count, SCROLL_WHEEL_LED);
}

static ssize_t razer_attr_write_mouse_scroll_matrix_effect_reactive(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_reactive(dev, attr, buf, count, SCROLL_WHEEL_LED);
}

/* Space-separated four-hex-digit PIDs of mice the dock has seen on its RF
 * channel within the last 30 s, or an empty line if none / not a Mouse
 * Dock Pro. */
static ssize_t razer_attr_read_nearby_mice(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_dock_pro_shared *shared = device->shared;
    unsigned short pids[RAZER_DOCK_PRO_MAX_NEARBY];
    unsigned long flags;
    ssize_t count = 0;
    int i;

    if (!shared)
        return sysfs_emit(buf, "\n");

    spin_lock_irqsave(&shared->nearby_lock, flags);
    if (!shared->nearby_jiffies || time_after(jiffies, shared->nearby_jiffies + 30 * HZ)) {
        spin_unlock_irqrestore(&shared->nearby_lock, flags);
        return sysfs_emit(buf, "\n");
    }
    memcpy(pids, shared->nearby_pids, sizeof(pids));
    spin_unlock_irqrestore(&shared->nearby_lock, flags);

    for (i = 0; i < RAZER_DOCK_PRO_MAX_NEARBY; i++) {
        if (pids[i] == 0)
            continue;
        count += sysfs_emit_at(buf, count, count ? " %04x" : "%04x", pids[i]);
    }
    count += sysfs_emit_at(buf, count, "\n");
    return count;
}

static ssize_t razer_attr_read_mouse_serial(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    char serial_string[51];
    int err;

    request = razer_chroma_standard_get_serial();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    strscpy(&serial_string[0], &response.arguments[0], 23);

    return sysfs_emit(buf, "%s\n", &serial_string[0]);
}

static ssize_t razer_attr_read_mouse_connected(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int link;
    int err;

    if (atomic_read(&device->pairing_busy))
        return -EBUSY;

    /* The '05 09' link report leads the heartbeat below by up to ~1 s, so
     * prefer it once the dock has sent one. */
    link = atomic_read(&device->shared->link_state);
    if (link != RAZER_DOCK_PRO_LINK_UNKNOWN)
        return sysfs_emit(buf, "%d\n", link == RAZER_DOCK_PRO_LINK_UP);

    /*
     * Query dock firmware via cmd=0xbf heartbeat instead of relaying a battery
     * GET to the mouse over RF.  args[1] of the response is the dock's
     * availability flag (1 = live, 0 = unavailable). This is a pure firmware
     * round-trip with no RF traffic, so it can be polled safely.
     */
    request = get_razer_report(0x00, 0xbf, 0x1f);
    request.transaction_id.id = 0x3F;
    err = razer_send_payload(device, &request, &response);
    if (err || response.status != RAZER_CMD_SUCCESSFUL || response.data_size < 2)
        return sysfs_emit(buf, "0\n");

    return sysfs_emit(buf, "%d\n", response.arguments[1] == 1);
}

/*
 * 0xbf reports a slot count followed by three bytes per slot: availability,
 * PID high byte and PID low byte. A stored PID remains present when its
 * availability flag is zero. Only slot 1 is a characterized relay target,
 * so its PID refreshes the shared paired_pid cache.
 */
static unsigned short razer_dock_pro_slot_pid(const struct razer_report *response, size_t slot_index)
{
    size_t offset = 1 + 3 * slot_index;

    return ((unsigned short)response->arguments[offset + 1] << 8) | response->arguments[offset + 2];
}

static unsigned short razer_dock_pro_slot1_pid(const struct razer_report *response)
{
    unsigned short pid;

    if (response->arguments[0] < 1)
        return 0;

    pid = razer_dock_pro_slot_pid(response, 0);
    return pid == 0xffff ? 0 : pid;
}

static void razer_set_shared_paired_pid(struct razer_accessory_device *device, unsigned short pid)
{
    unsigned long flags;
    if (!device->shared)
        return;
    spin_lock_irqsave(&device->shared->nearby_lock, flags);
    device->shared->paired_pid = pid;
    spin_unlock_irqrestore(&device->shared->nearby_lock, flags);
}

static int razer_dock_pro_query_slots(struct razer_accessory_device *device, struct razer_report *response, unsigned short *slot1_pid)
{
    unsigned short pid;
    struct razer_report request = get_razer_report(0x00, 0xbf, 0x1f);
    int err;

    if (atomic_read(&device->pairing_busy))
        return -EBUSY;

    request.transaction_id.id = 0x3F;
    err = razer_send_payload(device, &request, response);
    if (err)
        return err;
    if (response->status != RAZER_CMD_SUCCESSFUL)
        return -EIO;
    if (response->data_size < 1)
        return -EIO;
    if (response->arguments[0] > (sizeof(response->arguments) - 1) / 3)
        return -EIO;
    if (response->data_size < 1 + 3 * response->arguments[0])
        return -EIO;

    pid = razer_dock_pro_slot1_pid(response);
    razer_set_shared_paired_pid(device, pid);
    if (slot1_pid)
        *slot1_pid = pid;

    return 0;
}

static unsigned short razer_dock_pro_query_paired_pid(struct razer_accessory_device *device)
{
    struct razer_report response = {0};
    unsigned short pid;

    if (razer_dock_pro_query_slots(device, &response, &pid))
        return 0;

    return pid;
}

/*
 * The Naga Pro / Naga V2 Pro's own (non-dock) driver sends their unprefixed
 * "main" matrix effect (thumbgrid) through different command families than
 * every other docked mouse (razer_chroma_extended_matrix_effect_*, ZERO_LED):
 * the Naga Pro uses razer_chroma_mouse_extended_matrix_effect_* (BACKLIGHT_LED),
 * the Naga V2 Pro uses razer_naga_trinity_effect_* for none/static/spectrum/
 * breath and the BACKLIGHT_LED family for reactive - see razermouse_driver.c's
 * matrix_effect_* and matrix_custom_frame handlers. The generic
 * mouse_matrix_effect_* relay below only covers the generic family, so callers
 * need to special-case the Nagas.
 *
 * Takes device->lock when the paired_pid cache is empty, so callers must not
 * hold it. Each handler looks the PID up once and tests the local value.
 */
static unsigned short razer_dock_pro_paired_pid(struct razer_accessory_device *device)
{
    unsigned short pid = 0;
    unsigned long flags;

    if (!device->shared)
        return 0;

    spin_lock_irqsave(&device->shared->nearby_lock, flags);
    pid = device->shared->paired_pid;
    spin_unlock_irqrestore(&device->shared->nearby_lock, flags);

    if (!pid && !atomic_read(&device->pairing_busy))
        pid = razer_dock_pro_query_paired_pid(device);

    return pid;
}

static bool razer_pid_is_naga_v2(unsigned short pid)
{
    return pid == USB_DEVICE_ID_RAZER_NAGA_V2_PRO_WIRELESS;
}

static bool razer_pid_is_naga(unsigned short pid)
{
    switch (pid) {
    case USB_DEVICE_ID_RAZER_NAGA_PRO_WIRELESS:
    case USB_DEVICE_ID_RAZER_NAGA_V2_PRO_WIRELESS:
        return true;
    default:
        return false;
    }
}

static bool razer_pid_is_basilisk_v3_pro_35k(unsigned short pid)
{
    switch (pid) {
    case USB_DEVICE_ID_RAZER_BASILISK_V3_PRO_35K_WIRED:
    case USB_DEVICE_ID_RAZER_BASILISK_V3_PRO_35K_WIRELESS:
    case USB_DEVICE_ID_RAZER_BASILISK_V3_PRO_35K_PHANTOM_GREEN_EDITION_WIRED:
    case USB_DEVICE_ID_RAZER_BASILISK_V3_PRO_35K_PHANTOM_GREEN_EDITION_WIRELESS:
        return true;
    default:
        return false;
    }
}

static ssize_t razer_attr_read_paired_pid(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);

    return sysfs_emit(buf, "%04x\n", razer_dock_pro_query_paired_pid(device));
}

/**
 * Read device file "mouse_reported_dpi"
 *
 * Returns "x:y" as last announced by the paired mouse, or an empty line when
 * it has not announced one since the link came up.  No RF traffic.
 */
static ssize_t razer_attr_read_mouse_reported_dpi(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_dock_pro_shared *shared = device->shared;
    unsigned short dpi_x, dpi_y;
    unsigned long flags;
    bool valid;

    spin_lock_irqsave(&shared->nearby_lock, flags);
    valid = shared->reported_dpi_valid;
    dpi_x = shared->reported_dpi_x;
    dpi_y = shared->reported_dpi_y;
    spin_unlock_irqrestore(&shared->nearby_lock, flags);

    if (!valid)
        return sysfs_emit(buf, "\n");

    return sysfs_emit(buf, "%u:%u\n", dpi_x, dpi_y);
}

/* Format: slot:available:pid, including unknown PIDs and empty 0xffff slots. */
static ssize_t razer_attr_read_paired_slots(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report response = {0};
    size_t count, i;
    ssize_t written = 0;
    int err;

    err = razer_dock_pro_query_slots(device, &response, NULL);
    if (err)
        return err;

    count = response.arguments[0];
    for (i = 0; i < count; i++) {
        written += sysfs_emit_at(buf, written, "%s%zu:%u:%04x", i ? " " : "",
                                 i + 1, response.arguments[1 + 3 * i],
                                 razer_dock_pro_slot_pid(&response, i));
    }

    return written + sysfs_emit_at(buf, written, "\n");
}

static ssize_t razer_attr_read_mouse_firmware(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_standard_get_firmware_version();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "v%d.%d\n", response.arguments[0], response.arguments[1]);
}

static ssize_t razer_attr_read_mouse_matrix_brightness(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    /*
     * The 35K firmware rejects the matrix-wide brightness GET but answers
     * per-LED GETs. The ZERO_LED SET drives every LED, so the scroll wheel
     * value reflects it.
     */
    if (razer_pid_is_basilisk_v3_pro_35k(razer_dock_pro_paired_pid(device)))
        request = razer_chroma_extended_matrix_get_brightness(VARSTORE, SCROLL_WHEEL_LED);
    else
        request = razer_chroma_extended_matrix_get_brightness(VARSTORE, ZERO_LED);

    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return sysfs_emit(buf, "%d\n", response.arguments[2]);
}

static ssize_t razer_attr_write_mouse_matrix_brightness(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned char brightness = (unsigned char)simple_strtoul(buf, NULL, 10);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_extended_matrix_brightness(VARSTORE, ZERO_LED, brightness);
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_main_matrix_effect_wave(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    return razer_attr_write_mouse_matrix_effect_wave(dev, attr, buf, count, ZERO_LED);
}

static ssize_t razer_attr_write_mouse_main_matrix_effect_static(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned short paired_pid = razer_dock_pro_paired_pid(device);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (razer_pid_is_naga(paired_pid)) {
        if (count != 3) {
            printk(KERN_WARNING "razeraccessory: Static mode only accepts RGB (3byte)\n");
            return -EINVAL;
        }

        /* Naga thumbgrid requires a mode-switch report before the colour is set */
        request = get_razer_report(0x0f, 0x02, 0x06);
        request.arguments[2] = 0x08;
        err = razer_dock_send_mouse_payload(device, &request, &response);
        if (err)
            return err;

        request = razer_naga_trinity_effect_static((struct razer_rgb*)&buf[0]);
        err = razer_dock_send_mouse_payload(device, &request, &response);
        if (err)
            return err;

        return count;
    }

    return razer_attr_write_mouse_matrix_effect_static(dev, attr, buf, count, ZERO_LED);
}

static ssize_t razer_attr_write_mouse_main_matrix_effect_spectrum(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned short paired_pid = razer_dock_pro_paired_pid(device);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (razer_pid_is_naga(paired_pid)) {
        if (razer_pid_is_naga_v2(paired_pid))
            request = razer_naga_trinity_effect_spectrum();
        else
            request = razer_chroma_mouse_extended_matrix_effect_spectrum(VARSTORE, BACKLIGHT_LED);
        err = razer_dock_send_mouse_payload(device, &request, &response);
        if (err)
            return err;

        return count;
    }

    return razer_attr_write_mouse_matrix_effect_spectrum(dev, attr, buf, count, ZERO_LED);
}

static ssize_t razer_attr_write_mouse_main_matrix_effect_none(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned short paired_pid = razer_dock_pro_paired_pid(device);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (razer_pid_is_naga_v2(paired_pid)) {
        request = razer_naga_trinity_effect_none();
        err = razer_dock_send_mouse_payload(device, &request, &response);
        if (err)
            return err;

        return count;
    }

    return razer_attr_write_mouse_matrix_effect_none(dev, attr, buf, count, ZERO_LED);
}

static ssize_t razer_attr_write_mouse_main_matrix_effect_breath(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned short paired_pid = razer_dock_pro_paired_pid(device);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    if (razer_pid_is_naga_v2(paired_pid)) {
        switch (count) {
        case 3:
            request = razer_naga_trinity_effect_breathing_single((struct razer_rgb*)&buf[0]);
            break;
        case 6:
            request = razer_naga_trinity_effect_breathing_dual((struct razer_rgb*)&buf[0], (struct razer_rgb*)&buf[3]);
            break;
        default:
            request = razer_naga_trinity_effect_breathing_random();
            break;
        }

        err = razer_dock_send_mouse_payload(device, &request, &response);
        if (err)
            return err;

        return count;
    }

    if (razer_pid_is_naga(paired_pid)) {
        switch (count) {
        case 3:
            request = razer_chroma_mouse_extended_matrix_effect_breathing_single(VARSTORE, BACKLIGHT_LED, (struct razer_rgb*)&buf[0]);
            break;
        case 6:
            request = razer_chroma_mouse_extended_matrix_effect_breathing_dual(VARSTORE, BACKLIGHT_LED, (struct razer_rgb*)&buf[0], (struct razer_rgb*)&buf[3]);
            break;
        default:
            request = razer_chroma_mouse_extended_matrix_effect_breathing_random(VARSTORE, BACKLIGHT_LED);
            break;
        }

        err = razer_dock_send_mouse_payload(device, &request, &response);
        if (err)
            return err;

        return count;
    }

    return razer_attr_write_mouse_matrix_effect_breath(dev, attr, buf, count, ZERO_LED);
}

static ssize_t razer_attr_write_mouse_main_matrix_effect_reactive(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned short paired_pid = razer_dock_pro_paired_pid(device);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char speed;
    int err;

    if (razer_pid_is_naga(paired_pid)) {
        if (count != 4) {
            dev_warn(dev, "razeraccessory: Reactive only accepts Speed, RGB (4byte)\n");
            return -EINVAL;
        }

        speed = (unsigned char)buf[0];
        request = razer_chroma_mouse_extended_matrix_effect_reactive(VARSTORE, BACKLIGHT_LED, speed, (struct razer_rgb*)&buf[1]);
        err = razer_dock_send_mouse_payload(device, &request, &response);
        if (err)
            return err;

        return count;
    }

    return razer_attr_write_mouse_matrix_effect_reactive(dev, attr, buf, count, ZERO_LED);
}

static ssize_t razer_attr_write_mouse_main_matrix_effect_custom(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    request = razer_chroma_extended_matrix_effect_custom_frame();
    err = razer_dock_send_mouse_payload(device, &request, &response);
    if (err)
        return err;

    return count;
}

static ssize_t razer_attr_write_mouse_matrix_custom_frame(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    struct razer_report request = {0};
    struct razer_report response = {0};
    unsigned char row_id, start_col, stop_col;
    size_t offset = 0;
    size_t row_length;
    bool is_naga = razer_pid_is_naga(razer_dock_pro_paired_pid(device));
    int err;

    while(offset < count) {
        if(offset + 3 > count) {
            printk(KERN_ALERT "razeraccessory: Wrong Amount of data provided: Should be ROW_ID, START_COL, STOP_COL, N_RGB\n");
            return -EINVAL;
        }

        row_id = buf[offset++];
        start_col = buf[offset++];
        stop_col = buf[offset++];

        // Validate parameters
        if(start_col > stop_col) {
            printk(KERN_ALERT "razeraccessory: Start column (%u) is greater than end column (%u)\n", start_col, stop_col);
            return -EINVAL;
        }

        row_length = ((stop_col + 1) - start_col) * 3;

        if(count < offset + row_length) {
            printk(KERN_ALERT "razeraccessory: Not enough RGB to fill row (expecting %lu bytes of RGB data, got %lu)\n", row_length, (count - 3));
            return -EINVAL;
        }

        if (is_naga)
            request = razer_chroma_extended_matrix_set_custom_frame2(row_id, start_col, stop_col, (unsigned char*)&buf[offset], 0);
        else
            request = razer_chroma_extended_matrix_set_custom_frame(row_id, start_col, stop_col, (unsigned char*)&buf[offset]);

        err = razer_dock_send_mouse_payload(device, &request, &response);
        if (err)
            return err;

        offset += row_length;
    }

    return count;
}

/* The cached link state and DPI describe the previous pairing (or the time
 * before a host suspend), so drop them until the dock reports again. */
static void razer_reset_shared_link_state(struct razer_accessory_device *device)
{
    if (!device->shared)
        return;
    atomic_set(&device->shared->link_state, RAZER_DOCK_PRO_LINK_UNKNOWN);
    razer_dock_pro_clear_reported_dpi(device->shared);
}

/**
 * Write device file "pair"
 *
 * Pairs the Mouse Dock Pro with a mouse identified by its USB PID (hex string, e.g. "00ab").
 */
static ssize_t razer_attr_write_mouse_dock_pro_pair(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned int pid = (unsigned int)simple_strtoul(buf, NULL, 16);
    struct razer_report request = {0};
    struct razer_report response = {0};
    bool associated = false;
    int i;
    int err;

    atomic_set(&device->pairing_busy, 1);
    razer_reset_shared_link_state(device);

    /*
     * tid=0x1F is the dock's RF relay channel.  When no mouse is associated
     * the dock broadcasts pairing commands on this channel so a nearby mouse
     * can respond.  tid=0xFF is the LED/system firmware channel: it
     * acknowledges the commands but does not trigger RF scanning.
     */
    request = razer_chroma_misc_set_hyperpolling_wireless_dongle_pair_step1(0x01);
    request.transaction_id.id = 0x1F;
    err = razer_send_payload(device, &request, &response);
    if (err) {
        atomic_set(&device->pairing_busy, 0);
        return err;
    }

    request = razer_chroma_misc_set_hyperpolling_wireless_dongle_pair_step1(0x01);
    request.transaction_id.id = 0x1F;
    err = razer_send_payload(device, &request, &response);
    if (err) {
        atomic_set(&device->pairing_busy, 0);
        return err;
    }

    request = razer_chroma_misc_set_hyperpolling_wireless_dongle_pair_step2(pid);
    request.transaction_id.id = 0x1F;
    err = razer_send_payload(device, &request, &response);
    if (err) {
        atomic_set(&device->pairing_busy, 0);
        return err;
    }

    /*
     * Keep the dock in RF scan mode with periodic 0x86 keepalives (same
     * pattern as Synapse).  The dock answers BUSY while still scanning and
     * SUCCESS once a mouse has been associated, so we can break out as
     * soon as it flips — the v2 capture shows this typically happens in
     * 30-40 iterations but can be much faster.  The 33-iteration cap
     * (~1 s) matches the longest pairing window observed.  The sleep is
     * interruptible so a signal can abort.
     */
    for (i = 0; i < 33; i++) {
        if (schedule_timeout_interruptible(msecs_to_jiffies(30)) != 0)
            break;
        request = get_razer_report(0x00, 0x86, 0x03);
        request.transaction_id.id = 0xFF;
        err = razer_send_payload(device, &request, &response);
        if (!err && response.status == RAZER_CMD_SUCCESSFUL) {
            associated = true;
            break;
        }
    }

    request = get_razer_report(0x00, 0xb9, 0x01);
    request.transaction_id.id = 0x1F;
    err = razer_send_payload(device, &request, &response);

    /* Route Naga LED commands correctly until the next heartbeat refreshes slot 1. */
    if (associated && !err && (unsigned short)pid != 0)
        razer_set_shared_paired_pid(device, (unsigned short)pid);

    atomic_set(&device->pairing_busy, 0);
    return err ? err : count;
}

/**
 * Write device file "unpair"
 *
 * Unpairs the Mouse Dock Pro from a mouse identified by its USB PID (hex string, e.g. "00ab").
 */
static ssize_t razer_attr_write_mouse_dock_pro_unpair(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    unsigned int pid = (unsigned int)simple_strtoul(buf, NULL, 16);
    struct razer_report request = {0};
    struct razer_report response = {0};
    int err;

    atomic_set(&device->pairing_busy, 1);
    razer_reset_shared_link_state(device);

    request = razer_chroma_misc_set_hyperpolling_wireless_dongle_unpair(pid);
    request.transaction_id.id = 0x3F;
    err = razer_send_payload(device, &request, &response);

    razer_set_shared_paired_pid(device, 0);

    atomic_set(&device->pairing_busy, 0);
    return err ? err : count;
}

/*
 * Tell the dock to scan for nearby Razer mice and emit '05 37 ...' HID input
 * reports on interface 1.  Synapse 4 sends this as one of its first commands
 * at dock startup; without it the dock never broadcasts nearby announcements
 * on its own.  Single-byte payload 0x01 — meaning of other arg values not
 * characterised.  Caller must hold the dock's interface-0 device (only that
 * interface can carry feature reports via razer_send_payload).
 */
static void razer_mouse_dock_pro_start_scan(struct razer_accessory_device *device)
{
    /* Reuses pair_step1 because cmd=0x46 arg=0x01 is the same "begin RF
     * discovery" command both flows need — the builder ignores its `pid`
     * argument.  The dock takes ~10 s to surface a result on its '05 37 ...'
     * input channel. */
    struct razer_report request = razer_chroma_misc_set_hyperpolling_wireless_dongle_pair_step1(0);
    struct razer_report response = {0};
    int err;

    request.transaction_id.id = 0x3F;
    err = razer_send_payload(device, &request, &response);
    if (err)
        dev_warn(&device->usb_dev->dev, "nearby-mouse scan trigger failed (err=%d)\n", err);
}

/* One-shot trigger; the dock's scan is not continuous so the cache goes
 * stale after ~30 s.  Daemon writes here before reading nearby_mice. */
static ssize_t razer_attr_write_scan_for_mice(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct razer_accessory_device *device = dev_get_drvdata(dev);
    razer_mouse_dock_pro_start_scan(device);
    return count;
}

/**
 * Set up the device driver files

 *
 * Read only is 0444
 * Write only is 0220
 * Read and write is 0664
 */

static DEVICE_ATTR(test,                                    0660, razer_attr_read_test,                           razer_attr_write_test);
static DEVICE_ATTR(version,                                 0440, razer_attr_read_version,                        NULL);
static DEVICE_ATTR(device_type,                             0440, razer_attr_read_device_type,                    NULL);
static DEVICE_ATTR(device_mode,                             0660, razer_attr_read_device_mode,                    razer_attr_write_device_mode);
static DEVICE_ATTR(device_serial,                           0440, razer_attr_read_device_serial,                  NULL);
static DEVICE_ATTR(firmware_version,                        0440, razer_attr_read_firmware_version,               NULL);

static DEVICE_ATTR(matrix_effect_none,                      0220, NULL,                                           razer_attr_write_matrix_effect_none);
static DEVICE_ATTR(matrix_effect_spectrum,                  0220, NULL,                                           razer_attr_write_matrix_effect_spectrum);
static DEVICE_ATTR(matrix_effect_static,                    0220, NULL,                                           razer_attr_write_matrix_effect_static);
static DEVICE_ATTR(matrix_effect_reactive,                  0220, NULL,                                           razer_attr_write_matrix_effect_reactive);
static DEVICE_ATTR(matrix_effect_breath,                    0220, NULL,                                           razer_attr_write_matrix_effect_breath);
static DEVICE_ATTR(matrix_effect_custom,                    0220, NULL,                                           razer_attr_write_matrix_effect_custom);
static DEVICE_ATTR(matrix_effect_wave,                      0220, NULL,                                           razer_attr_write_matrix_effect_wave);
static DEVICE_ATTR(matrix_effect_blinking,                  0220, NULL,                                           razer_attr_write_matrix_effect_blinking);
static DEVICE_ATTR(matrix_effect_starlight,                 0220, NULL,                                           razer_attr_write_matrix_effect_starlight);
static DEVICE_ATTR(matrix_brightness,                       0660, razer_attr_read_matrix_brightness,              razer_attr_write_matrix_brightness);
static DEVICE_ATTR(matrix_custom_frame,                     0220, NULL,                                           razer_attr_write_matrix_custom_frame);
static DEVICE_ATTR(matrix_reactive_trigger,                 0220, NULL,                                           razer_attr_write_matrix_reactive_trigger);

static DEVICE_ATTR(charging_led_brightness,                 0660, razer_attr_read_charging_led_brightness,        razer_attr_write_charging_led_brightness);
static DEVICE_ATTR(charging_matrix_effect_wave,             0220, NULL,                                           razer_attr_write_charging_matrix_effect_wave);
static DEVICE_ATTR(charging_matrix_effect_spectrum,         0220, NULL,                                           razer_attr_write_charging_matrix_effect_spectrum);
static DEVICE_ATTR(charging_matrix_effect_breath,           0220, NULL,                                           razer_attr_write_charging_matrix_effect_breath);
static DEVICE_ATTR(charging_matrix_effect_static,           0220, NULL,                                           razer_attr_write_charging_matrix_effect_static);
static DEVICE_ATTR(charging_matrix_effect_none,             0220, NULL,                                           razer_attr_write_charging_matrix_effect_none);

static DEVICE_ATTR(fast_charging_led_brightness,            0660, razer_attr_read_fast_charging_led_brightness,   razer_attr_write_fast_charging_led_brightness);
static DEVICE_ATTR(fast_charging_matrix_effect_wave,        0220, NULL,                                           razer_attr_write_fast_charging_matrix_effect_wave);
static DEVICE_ATTR(fast_charging_matrix_effect_spectrum,    0220, NULL,                                           razer_attr_write_fast_charging_matrix_effect_spectrum);
static DEVICE_ATTR(fast_charging_matrix_effect_breath,      0220, NULL,                                           razer_attr_write_fast_charging_matrix_effect_breath);
static DEVICE_ATTR(fast_charging_matrix_effect_static,      0220, NULL,                                           razer_attr_write_fast_charging_matrix_effect_static);
static DEVICE_ATTR(fast_charging_matrix_effect_none,        0220, NULL,                                           razer_attr_write_fast_charging_matrix_effect_none);

static DEVICE_ATTR(fully_charged_led_brightness,            0660, razer_attr_read_fully_charged_led_brightness,   razer_attr_write_fully_charged_led_brightness);
static DEVICE_ATTR(fully_charged_matrix_effect_wave,        0220, NULL,                                           razer_attr_write_fully_charged_matrix_effect_wave);
static DEVICE_ATTR(fully_charged_matrix_effect_spectrum,    0220, NULL,                                           razer_attr_write_fully_charged_matrix_effect_spectrum);
static DEVICE_ATTR(fully_charged_matrix_effect_breath,      0220, NULL,                                           razer_attr_write_fully_charged_matrix_effect_breath);
static DEVICE_ATTR(fully_charged_matrix_effect_static,      0220, NULL,                                           razer_attr_write_fully_charged_matrix_effect_static);
static DEVICE_ATTR(fully_charged_matrix_effect_none,        0220, NULL,                                           razer_attr_write_fully_charged_matrix_effect_none);

static DEVICE_ATTR(pair,                                    0220, NULL,                                           razer_attr_write_mouse_dock_pro_pair);
static DEVICE_ATTR(unpair,                                  0220, NULL,                                           razer_attr_write_mouse_dock_pro_unpair);

static DEVICE_ATTR(reset_channels,                          0220, NULL,                                           razer_attr_write_reset_channels);
static DEVICE_ATTR(channel1_size,                           0660, razer_attr_read_channel1_size,                  razer_attr_write_channel1_size);
static DEVICE_ATTR(channel2_size,                           0660, razer_attr_read_channel2_size,                  razer_attr_write_channel2_size);
static DEVICE_ATTR(channel3_size,                           0660, razer_attr_read_channel3_size,                  razer_attr_write_channel3_size);
static DEVICE_ATTR(channel4_size,                           0660, razer_attr_read_channel4_size,                  razer_attr_write_channel4_size);
static DEVICE_ATTR(channel5_size,                           0660, razer_attr_read_channel5_size,                  razer_attr_write_channel5_size);
static DEVICE_ATTR(channel6_size,                           0660, razer_attr_read_channel6_size,                  razer_attr_write_channel6_size);
static DEVICE_ATTR(channel1_led_brightness,                 0660, razer_attr_read_channel1_led_brightness,        razer_attr_write_channel1_led_brightness);
static DEVICE_ATTR(channel2_led_brightness,                 0660, razer_attr_read_channel2_led_brightness,        razer_attr_write_channel2_led_brightness);
static DEVICE_ATTR(channel3_led_brightness,                 0660, razer_attr_read_channel3_led_brightness,        razer_attr_write_channel3_led_brightness);
static DEVICE_ATTR(channel4_led_brightness,                 0660, razer_attr_read_channel4_led_brightness,        razer_attr_write_channel4_led_brightness);
static DEVICE_ATTR(channel5_led_brightness,                 0660, razer_attr_read_channel5_led_brightness,        razer_attr_write_channel5_led_brightness);
static DEVICE_ATTR(channel6_led_brightness,                 0660, razer_attr_read_channel6_led_brightness,        razer_attr_write_channel6_led_brightness);

static DEVICE_ATTR(is_mug_present,                          0440, razer_attr_read_is_mug_present,                 NULL);

static DEVICE_ATTR(poll_rate,                               0660, razer_attr_read_mouse_poll_rate,                      razer_attr_write_mouse_poll_rate);
static DEVICE_ATTR(dpi,                                     0660, razer_attr_read_mouse_dpi,                            razer_attr_write_mouse_dpi);
static DEVICE_ATTR(dpi_stages,                              0660, razer_attr_read_mouse_dpi_stages,                     razer_attr_write_mouse_dpi_stages);
static DEVICE_ATTR(charge_level,                            0440, razer_attr_read_mouse_get_battery,                    NULL);
static DEVICE_ATTR(charge_status,                           0440, razer_attr_read_mouse_is_charging,                    NULL);
static DEVICE_ATTR(charge_effect,                           0220, NULL,                                                 razer_attr_write_mouse_charge_effect);
static DEVICE_ATTR(charge_colour,                           0220, NULL,                                                 razer_attr_write_mouse_charge_colour);
static DEVICE_ATTR(mouse_scroll_mode,                       0660, razer_attr_read_mouse_scroll_mode,                    razer_attr_write_mouse_scroll_mode);
static DEVICE_ATTR(mouse_scroll_acceleration,               0660, razer_attr_read_mouse_scroll_acceleration,            razer_attr_write_mouse_scroll_acceleration);
static DEVICE_ATTR(mouse_scroll_smart_reel,                 0660, razer_attr_read_mouse_scroll_smart_reel,              razer_attr_write_mouse_scroll_smart_reel);
static DEVICE_ATTR(device_idle_time,                        0660, razer_attr_read_mouse_device_idle_time,               razer_attr_write_mouse_device_idle_time);
static DEVICE_ATTR(charge_low_threshold,                    0660, razer_attr_read_mouse_charge_low_threshold,           razer_attr_write_mouse_charge_low_threshold);
static DEVICE_ATTR(mouse_logo_led_brightness,               0660, razer_attr_read_mouse_logo_led_brightness,            razer_attr_write_mouse_logo_led_brightness);
static DEVICE_ATTR(mouse_scroll_led_brightness,             0660, razer_attr_read_mouse_scroll_led_brightness,          razer_attr_write_mouse_scroll_led_brightness);
static DEVICE_ATTR(mouse_logo_matrix_effect_wave,           0220, NULL,                                           razer_attr_write_mouse_logo_matrix_effect_wave);
static DEVICE_ATTR(mouse_logo_matrix_effect_static,         0220, NULL,                                           razer_attr_write_mouse_logo_matrix_effect_static);
static DEVICE_ATTR(mouse_logo_matrix_effect_spectrum,       0220, NULL,                                           razer_attr_write_mouse_logo_matrix_effect_spectrum);
static DEVICE_ATTR(mouse_logo_matrix_effect_none,           0220, NULL,                                           razer_attr_write_mouse_logo_matrix_effect_none);
static DEVICE_ATTR(mouse_logo_matrix_effect_breath,         0220, NULL,                                           razer_attr_write_mouse_logo_matrix_effect_breath);
static DEVICE_ATTR(mouse_logo_matrix_effect_reactive,       0220, NULL,                                           razer_attr_write_mouse_logo_matrix_effect_reactive);
static DEVICE_ATTR(mouse_scroll_matrix_effect_wave,         0220, NULL,                                           razer_attr_write_mouse_scroll_matrix_effect_wave);
static DEVICE_ATTR(mouse_scroll_matrix_effect_static,       0220, NULL,                                           razer_attr_write_mouse_scroll_matrix_effect_static);
static DEVICE_ATTR(mouse_scroll_matrix_effect_spectrum,     0220, NULL,                                           razer_attr_write_mouse_scroll_matrix_effect_spectrum);
static DEVICE_ATTR(mouse_scroll_matrix_effect_none,         0220, NULL,                                           razer_attr_write_mouse_scroll_matrix_effect_none);
static DEVICE_ATTR(mouse_scroll_matrix_effect_breath,       0220, NULL,                                           razer_attr_write_mouse_scroll_matrix_effect_breath);
static DEVICE_ATTR(mouse_scroll_matrix_effect_reactive,     0220, NULL,                                           razer_attr_write_mouse_scroll_matrix_effect_reactive);

static DEVICE_ATTR(mouse_serial,                            0440, razer_attr_read_mouse_serial,                  NULL);
static DEVICE_ATTR(mouse_connected,                         0440, razer_attr_read_mouse_connected,               NULL);
static DEVICE_ATTR(paired_pid,                              0440, razer_attr_read_paired_pid,                    NULL);
static DEVICE_ATTR(mouse_reported_dpi,                      0440, razer_attr_read_mouse_reported_dpi,            NULL);
static DEVICE_ATTR(paired_slots,                            0440, razer_attr_read_paired_slots,                  NULL);
static DEVICE_ATTR(nearby_mice,                             0440, razer_attr_read_nearby_mice,                   NULL);
static DEVICE_ATTR(scan_for_mice,                           0220, NULL,                                          razer_attr_write_scan_for_mice);
static DEVICE_ATTR(mouse_firmware,                          0440, razer_attr_read_mouse_firmware,                NULL);
static DEVICE_ATTR(mouse_matrix_brightness,                 0660, razer_attr_read_mouse_matrix_brightness,       razer_attr_write_mouse_matrix_brightness);
static DEVICE_ATTR(mouse_matrix_effect_wave,                0220, NULL,                                           razer_attr_write_mouse_main_matrix_effect_wave);
static DEVICE_ATTR(mouse_matrix_effect_static,              0220, NULL,                                           razer_attr_write_mouse_main_matrix_effect_static);
static DEVICE_ATTR(mouse_matrix_effect_spectrum,            0220, NULL,                                           razer_attr_write_mouse_main_matrix_effect_spectrum);
static DEVICE_ATTR(mouse_matrix_effect_none,                0220, NULL,                                           razer_attr_write_mouse_main_matrix_effect_none);
static DEVICE_ATTR(mouse_matrix_effect_breath,              0220, NULL,                                           razer_attr_write_mouse_main_matrix_effect_breath);
static DEVICE_ATTR(mouse_matrix_effect_reactive,            0220, NULL,                                           razer_attr_write_mouse_main_matrix_effect_reactive);
static DEVICE_ATTR(mouse_matrix_effect_custom,              0220, NULL,                                           razer_attr_write_mouse_main_matrix_effect_custom);
static DEVICE_ATTR(mouse_matrix_custom_frame,               0220, NULL,                                           razer_attr_write_mouse_matrix_custom_frame);

static void razer_accessory_init(struct razer_accessory_device *dev, struct usb_interface *intf, struct hid_device *hdev)
{
    struct usb_device *usb_dev = interface_to_usbdev(intf);
    unsigned int rand_serial = 0;

    // Initialise mutex
    mutex_init(&dev->lock);
    atomic_set(&dev->pairing_busy, 0);
    // Setup values
    dev->hdev = hdev;
    dev->usb_dev = usb_dev;
    dev->usb_vid = usb_dev->descriptor.idVendor;
    dev->usb_pid = usb_dev->descriptor.idProduct;
    dev->usb_interface_protocol = intf->cur_altsetting->desc.bInterfaceProtocol;

    // Get a "random" integer
    get_random_bytes(&rand_serial, sizeof(unsigned int));
    sprintf(dev->serial, "MUG%012u", rand_serial);
}

/**
 * Say that we want to allow EV_KEY events and that we want to allow KEY_PROG1 events specifically
 */
static int razer_setup_input(struct input_dev *input, struct hid_device *hdev)
{
    __set_bit(EV_KEY, input->evbit);
    __set_bit(KEY_PROG1, input->keybit);

    return 0;
}

/**
 * Setup the input device now that its been added to our struct
 */
static int razer_input_configured(struct hid_device *hdev, struct hid_input *hi)
{
    struct razer_accessory_device *device = hid_get_drvdata(hdev);
    int ret;

    ret = razer_setup_input(device->input, hdev);
    if (ret) {
        hid_err(hdev, "magicmouse setup input failed (%d)\n", ret);
        /* clean msc->input to notify probe() of the failure */
        device->input = NULL;
        return ret;
    }

    return 0;
}

/**
 * Basically map a hid input to our structure
 */
static int razer_input_mapping(struct hid_device *hdev, struct hid_input *hi, struct hid_field *field,    struct hid_usage *usage, unsigned long **bit, int *max)
{
    struct razer_accessory_device *device = hid_get_drvdata(hdev);

    if (!device->input)
        device->input = hi->input;

    return 0;
}

/**
 * Match method checks whether this driver should be used for a given HID device
 */
static bool razer_accessory_match(struct hid_device *hdev, bool ignore_special_driver)
{
    struct usb_interface *intf;
    struct usb_device *usb_dev;

    if (!hid_is_usb(hdev))
        return false;

    intf = to_usb_interface(hdev->dev.parent);
    usb_dev = interface_to_usbdev(intf);

    switch (usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        /* Interface 0 = control transfers (feature reports for LEDs,
         * pair/unpair, paired-mouse passthrough).  Interface 1 = HID
         * input reports including nearby-mouse announcements on EP 0x82.
         * Interface 2 carries the paired mouse's HID keyboard-usage
         * passthrough (e.g. the Naga's side-button panel) - claim it as
         * well so hid-core's default input mapping turns those reports
         * into normal key events instead of them being dropped. */
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        if (intf->cur_altsetting->desc.bInterfaceNumber != 0) {
            hid_info(hdev, "skipping secondary interface\n");
            return false;
        }
    }

    return true;
}

/**
 * Probe method is ran whenever a device is binded to the driver
 */
static int razer_accessory_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
    int retval = 0;
    unsigned char expected_protocol = USB_INTERFACE_PROTOCOL_MOUSE;
    struct usb_interface *intf;
    struct usb_device *usb_dev;
    struct razer_accessory_device *dev = NULL;
    int err;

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
    razer_accessory_init(dev, intf, hdev);

    if (usb_dev->descriptor.idProduct == USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO) {
        dev->shared = razer_dock_pro_shared_get(usb_dev);
        if (!dev->shared) {
            kfree(dev);
            return -ENOMEM;
        }
        dev_info(&intf->dev, "Mouse Dock Pro interface %u attached\n",
                 intf->cur_altsetting->desc.bInterfaceNumber);
    }

    switch(usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        expected_protocol = 0;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        expected_protocol = USB_INTERFACE_PROTOCOL_MOUSE;
        break;

    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        expected_protocol = USB_INTERFACE_PROTOCOL_KEYBOARD;
        break;
    }

    if(dev->usb_interface_protocol == expected_protocol) {
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_version);                               // Get driver version
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_test);                                  // Test mode
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_device_type);                           // Get string of device type
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_device_mode);                           // Get string of device mode
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_device_serial);                         // Get string of device serial
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_firmware_version);                      // Get string of device fw version

        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_custom_frame);                   // Custom effect frame
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_none);                    // No effect
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_static);                  // Static effect
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_breath);                  // Breathing effect
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_custom);                  // Custom effect
        CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_brightness);                     // Brightness

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
            // Razer has also added a "Fast Wave" effect for at least this device
            // which uses the same effect command but a speed parameter of 0x10.
            // It has not been implemented.
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charging_led_brightness);           // Charging effects
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charging_matrix_effect_wave);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charging_matrix_effect_spectrum);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charging_matrix_effect_breath);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charging_matrix_effect_static);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charging_matrix_effect_none);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fast_charging_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fast_charging_matrix_effect_wave);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fast_charging_matrix_effect_spectrum);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fast_charging_matrix_effect_breath);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fast_charging_matrix_effect_static);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fast_charging_matrix_effect_none);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fully_charged_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fully_charged_matrix_effect_wave);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fully_charged_matrix_effect_spectrum);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fully_charged_matrix_effect_breath);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fully_charged_matrix_effect_static);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_fully_charged_matrix_effect_none);
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
        case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
            // Device initial brightness is always 100% anyway
            dev->saved_brightness = 0xFF;
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
        case USB_DEVICE_ID_RAZER_CORE:
        case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
        case USB_DEVICE_ID_RAZER_NOMMO_PRO:
        case USB_DEVICE_ID_RAZER_FIREFLY:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
        case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        case USB_DEVICE_ID_RAZER_CHROMA_BASE:
        case USB_DEVICE_ID_RAZER_CHROMA_HDK:
        case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
        case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
        case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
        case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        case USB_DEVICE_ID_RAZER_RAPTOR_27:
        case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
        case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
        case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_spectrum);            // Spectrum effect
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_FIREFLY:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
        case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        case USB_DEVICE_ID_RAZER_CORE:
        case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        case USB_DEVICE_ID_RAZER_CHROMA_HDK:
        case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        case USB_DEVICE_ID_RAZER_CHROMA_BASE:
        case USB_DEVICE_ID_RAZER_NOMMO_PRO:
        case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
        case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
        case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
        case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        case USB_DEVICE_ID_RAZER_RAPTOR_27:
        case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
        case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
        case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_wave);                // Wave effect
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
        case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        case USB_DEVICE_ID_RAZER_FIREFLY:
        case USB_DEVICE_ID_RAZER_CORE:
        case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_reactive);            // Reactive
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_reactive_trigger);           // Reactive trigger
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_CHROMA_MUG:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_is_mug_present);                    // Is cup present
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_blinking);            // Blinking effect
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
        case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_matrix_effect_starlight);
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_reset_channels);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel1_size);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel2_size);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel3_size);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel4_size);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel5_size);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel6_size);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel1_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel2_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel3_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel4_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel5_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_channel6_led_brightness);
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_poll_rate);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_dpi);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_dpi_stages);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charge_level);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charge_status);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charge_effect);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charge_colour);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_device_idle_time);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_charge_low_threshold);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_serial);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_connected);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_paired_pid);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_reported_dpi);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_paired_slots);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_nearby_mice);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_scan_for_mice);

            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_firmware);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_pair);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_unpair);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_effect_wave);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_effect_static);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_effect_spectrum);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_effect_none);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_effect_breath);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_effect_reactive);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_effect_custom);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_matrix_custom_frame);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_logo_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_wave);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_static);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_spectrum);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_none);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_breath);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_reactive);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_led_brightness);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_wave);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_static);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_spectrum);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_none);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_breath);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_reactive);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_mode);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_acceleration);
            CREATE_DEVICE_FILE(&hdev->dev, &dev_attr_mouse_scroll_smart_reel);

            mutex_lock(&dev->shared->ctrl_lock);
            dev->shared->ctrl_hdev = hdev;
            mutex_unlock(&dev->shared->ctrl_lock);
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
        // Needs to be in "Normal" mode for idle effects to function properly
        case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
            break;

        default:
            // Needs to be in "Driver" mode just to function
            err = razer_set_device_mode(dev, 0x03, 0x00);
            if (err)
                return err;
            break;
        }
    }

    hid_set_drvdata(hdev, dev);
    dev_set_drvdata(&hdev->dev, dev);

    if(hid_parse(hdev)) {
        hid_err(hdev, "parse failed\n");
        goto exit_free;
    }

    if (hid_hw_start(hdev, HID_CONNECT_DEFAULT)) {
        hid_err(hdev, "hw start failed\n");
        goto exit_free;
    }

    /* usbhid only polls the interrupt endpoint while the device is open, so
     * without this the link and nearby-mice reports on interface 1 would be
     * lost whenever no userspace process holds its input device. */
    if (dev->shared && intf->cur_altsetting->desc.bInterfaceNumber == 1) {
        err = hid_hw_open(hdev);
        if (err)
            hid_warn(hdev, "failed to open for link reports: %d\n", err);
        else
            dev->hw_opened = true;
    }

    usb_disable_autosuspend(usb_dev);

    return 0;

exit_free:
    razer_dock_pro_shared_put(dev->shared);
    kfree(dev);
    return retval;
}

/**
 * Unbind function
 */
static void razer_accessory_disconnect(struct hid_device *hdev)
{
    unsigned char expected_protocol = USB_INTERFACE_PROTOCOL_MOUSE;
    struct razer_accessory_device *dev;
    struct usb_interface *intf = to_usb_interface(hdev->dev.parent);
    struct usb_device *usb_dev = interface_to_usbdev(intf);

    dev = hid_get_drvdata(hdev);

    switch(usb_dev->descriptor.idProduct) {
    case USB_DEVICE_ID_RAZER_CORE:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2:
    case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
    case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
    case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
    case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
    case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
    case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
    case USB_DEVICE_ID_RAZER_RAPTOR_27:
    case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
    case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        expected_protocol = 0;
        break;

    case USB_DEVICE_ID_RAZER_FIREFLY:
    case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
    case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
    case USB_DEVICE_ID_RAZER_CHROMA_MUG:
    case USB_DEVICE_ID_RAZER_CHROMA_HDK:
    case USB_DEVICE_ID_RAZER_CHROMA_BASE:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
    case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
    case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        expected_protocol = USB_INTERFACE_PROTOCOL_MOUSE;
        break;

    case USB_DEVICE_ID_RAZER_NOMMO_PRO:
    case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
    case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
    case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
    case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
    case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
        expected_protocol = USB_INTERFACE_PROTOCOL_KEYBOARD;
        break;
    }

    if(dev->usb_interface_protocol == expected_protocol) {
        device_remove_file(&hdev->dev, &dev_attr_version);                               // Get driver version
        device_remove_file(&hdev->dev, &dev_attr_test);                                  // Test mode
        device_remove_file(&hdev->dev, &dev_attr_device_type);                           // Get string of device type
        device_remove_file(&hdev->dev, &dev_attr_device_mode);                           // Get string of device mode
        device_remove_file(&hdev->dev, &dev_attr_device_serial);                         // Get string of device serial
        device_remove_file(&hdev->dev, &dev_attr_firmware_version);                      // Get string of device fw version

        device_remove_file(&hdev->dev, &dev_attr_matrix_custom_frame);                   // Custom effect frame
        device_remove_file(&hdev->dev, &dev_attr_matrix_effect_none);                    // No effect
        device_remove_file(&hdev->dev, &dev_attr_matrix_effect_static);                  // Static effect
        device_remove_file(&hdev->dev, &dev_attr_matrix_effect_breath);                  // Breathing effect
        device_remove_file(&hdev->dev, &dev_attr_matrix_effect_custom);                  // Custom effect
        device_remove_file(&hdev->dev, &dev_attr_matrix_brightness);                     // Brightness

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
            device_remove_file(&hdev->dev, &dev_attr_charging_led_brightness);           // Charging effects
            device_remove_file(&hdev->dev, &dev_attr_charging_matrix_effect_wave);
            device_remove_file(&hdev->dev, &dev_attr_charging_matrix_effect_spectrum);
            device_remove_file(&hdev->dev, &dev_attr_charging_matrix_effect_breath);
            device_remove_file(&hdev->dev, &dev_attr_charging_matrix_effect_static);
            device_remove_file(&hdev->dev, &dev_attr_charging_matrix_effect_none);
            device_remove_file(&hdev->dev, &dev_attr_fast_charging_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_fast_charging_matrix_effect_wave);
            device_remove_file(&hdev->dev, &dev_attr_fast_charging_matrix_effect_spectrum);
            device_remove_file(&hdev->dev, &dev_attr_fast_charging_matrix_effect_breath);
            device_remove_file(&hdev->dev, &dev_attr_fast_charging_matrix_effect_static);
            device_remove_file(&hdev->dev, &dev_attr_fast_charging_matrix_effect_none);
            device_remove_file(&hdev->dev, &dev_attr_fully_charged_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_fully_charged_matrix_effect_wave);
            device_remove_file(&hdev->dev, &dev_attr_fully_charged_matrix_effect_spectrum);
            device_remove_file(&hdev->dev, &dev_attr_fully_charged_matrix_effect_breath);
            device_remove_file(&hdev->dev, &dev_attr_fully_charged_matrix_effect_static);
            device_remove_file(&hdev->dev, &dev_attr_fully_charged_matrix_effect_none);
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO:
        case USB_DEVICE_ID_RAZER_CORE:
        case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
        case USB_DEVICE_ID_RAZER_NOMMO_PRO:
        case USB_DEVICE_ID_RAZER_FIREFLY:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
        case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        case USB_DEVICE_ID_RAZER_CHROMA_BASE:
        case USB_DEVICE_ID_RAZER_CHROMA_HDK:
        case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
        case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
        case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
        case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        case USB_DEVICE_ID_RAZER_RAPTOR_27:
        case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
        case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
        case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_spectrum);            // Spectrum effect
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_FIREFLY:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        case USB_DEVICE_ID_RAZER_CORE:
        case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        case USB_DEVICE_ID_RAZER_CHROMA_MUG:
        case USB_DEVICE_ID_RAZER_CHROMA_HDK:
        case USB_DEVICE_ID_RAZER_CHROMA_BASE:
        case USB_DEVICE_ID_RAZER_NOMMO_PRO:
        case USB_DEVICE_ID_RAZER_NOMMO_CHROMA:
        case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
        case USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA:
        case USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA:
        case USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA:
        case USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO:
        case USB_DEVICE_ID_RAZER_RAPTOR_27:
        case USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2:
        case USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC:
        case USB_DEVICE_ID_RAZER_TOMAHAWK_ATX:
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_wave);                // Wave effect
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX:
        case USB_DEVICE_ID_RAZER_FIREFLY_V2:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED:
        case USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL:
        case USB_DEVICE_ID_RAZER_STRIDER_CHROMA:
        case USB_DEVICE_ID_RAZER_FIREFLY:
        case USB_DEVICE_ID_RAZER_CORE:
        case USB_DEVICE_ID_RAZER_CORE_X_CHROMA:
        case USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA:
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_reactive);            // Reactive
            device_remove_file(&hdev->dev, &dev_attr_matrix_reactive_trigger);           // Reactive trigger
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_CHROMA_MUG:
            device_remove_file(&hdev->dev, &dev_attr_is_mug_present);                    // Is cup present
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_blinking);            // Blinking effect
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION:
            device_remove_file(&hdev->dev, &dev_attr_matrix_effect_starlight);
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER:
            device_remove_file(&hdev->dev, &dev_attr_reset_channels);
            device_remove_file(&hdev->dev, &dev_attr_channel1_size);
            device_remove_file(&hdev->dev, &dev_attr_channel2_size);
            device_remove_file(&hdev->dev, &dev_attr_channel3_size);
            device_remove_file(&hdev->dev, &dev_attr_channel4_size);
            device_remove_file(&hdev->dev, &dev_attr_channel5_size);
            device_remove_file(&hdev->dev, &dev_attr_channel6_size);
            device_remove_file(&hdev->dev, &dev_attr_channel1_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_channel2_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_channel3_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_channel4_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_channel5_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_channel6_led_brightness);
            break;
        }

        switch(usb_dev->descriptor.idProduct) {
        case USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO:
            mutex_lock(&dev->shared->ctrl_lock);
            dev->shared->ctrl_hdev = NULL;
            mutex_unlock(&dev->shared->ctrl_lock);

            device_remove_file(&hdev->dev, &dev_attr_poll_rate);
            device_remove_file(&hdev->dev, &dev_attr_dpi);
            device_remove_file(&hdev->dev, &dev_attr_dpi_stages);
            device_remove_file(&hdev->dev, &dev_attr_charge_level);
            device_remove_file(&hdev->dev, &dev_attr_charge_status);
            device_remove_file(&hdev->dev, &dev_attr_charge_effect);
            device_remove_file(&hdev->dev, &dev_attr_charge_colour);
            device_remove_file(&hdev->dev, &dev_attr_device_idle_time);
            device_remove_file(&hdev->dev, &dev_attr_charge_low_threshold);
            device_remove_file(&hdev->dev, &dev_attr_mouse_serial);
            device_remove_file(&hdev->dev, &dev_attr_mouse_connected);
            device_remove_file(&hdev->dev, &dev_attr_paired_pid);
            device_remove_file(&hdev->dev, &dev_attr_mouse_reported_dpi);
            device_remove_file(&hdev->dev, &dev_attr_paired_slots);
            device_remove_file(&hdev->dev, &dev_attr_nearby_mice);
            device_remove_file(&hdev->dev, &dev_attr_scan_for_mice);
            device_remove_file(&hdev->dev, &dev_attr_mouse_firmware);
            device_remove_file(&hdev->dev, &dev_attr_pair);
            device_remove_file(&hdev->dev, &dev_attr_unpair);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_brightness);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_effect_wave);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_effect_static);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_effect_spectrum);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_effect_none);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_effect_breath);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_effect_reactive);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_effect_custom);
            device_remove_file(&hdev->dev, &dev_attr_mouse_matrix_custom_frame);
            device_remove_file(&hdev->dev, &dev_attr_mouse_logo_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_wave);
            device_remove_file(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_static);
            device_remove_file(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_spectrum);
            device_remove_file(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_none);
            device_remove_file(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_breath);
            device_remove_file(&hdev->dev, &dev_attr_mouse_logo_matrix_effect_reactive);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_led_brightness);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_wave);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_static);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_spectrum);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_none);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_breath);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_matrix_effect_reactive);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_mode);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_acceleration);
            device_remove_file(&hdev->dev, &dev_attr_mouse_scroll_smart_reel);
            break;
        }
    }

    if (dev->hw_opened)
        hid_hw_close(hdev);

    hid_hw_stop(hdev);

    /* No report can queue link_work once interface 1 has stopped; whichever
     * interface drops the last reference has flushed it here. */
    if (dev->shared)
        cancel_work_sync(&dev->shared->link_work);

    razer_dock_pro_shared_put(dev->shared);
    kfree(dev);
    hid_info(hdev, "Razer Device disconnected\n");
}

/**
 * Converts interrupt event into PROG1 keypress
 *
 * Checks if we get the event were after.
 * Creates a keypress event of KEY_PROG1
 *
 * input_report_key generates an event
 * input_sync says were finished, all events are complete. Is useful when setting up other events as they might take multiple statements to complete an event like relative events
 *
 * data[1] == 0xa0 if mug is present
 */
/*
 * Wire format of a nearby-mouse announcement on EP 0x82 of the Mouse Dock Pro:
 *
 *   05 37 <flags> <count> <pid_hi> <pid_lo> <pid_hi> <pid_lo> ... 00 00 ...
 *
 * Bytes 4 onwards hold up to RAZER_DOCK_PRO_MAX_NEARBY two-byte big-endian
 * PIDs, zero-padded.  Header bytes are checked by the caller so unrelated
 * input reports skip the spinlock entirely.
 */
static void razer_dock_pro_update_nearby(struct razer_dock_pro_shared *shared, u8 *data)
{
    unsigned short pids[RAZER_DOCK_PRO_MAX_NEARBY] = {0};
    unsigned long flags;
    int slot = 0;
    int offset;

    for (offset = 4; offset + 1 < 16 && slot < RAZER_DOCK_PRO_MAX_NEARBY; offset += 2) {
        unsigned short pid = ((unsigned short)data[offset] << 8) | data[offset + 1];
        if (pid == 0)
            break;
        pids[slot++] = pid;
    }

    spin_lock_irqsave(&shared->nearby_lock, flags);
    memcpy(shared->nearby_pids, pids, sizeof(pids));
    shared->nearby_jiffies = jiffies;
    spin_unlock_irqrestore(&shared->nearby_lock, flags);
}

/*
 * Link report on EP 0x82 of the Mouse Dock Pro:
 *
 *   05 09 <state> 01 00 ...
 *
 * state 0x03 = RF link to the paired mouse up, 0x02 = down (mouse off, asleep
 * or out of range).  The dock repeats it without a change, so only a
 * transition wakes userspace.  Meaning of byte 3 is not characterised.
 */
static void razer_dock_pro_update_link(struct razer_dock_pro_shared *shared, u8 state)
{
    int link;

    switch (state) {
    case 0x02:
        link = RAZER_DOCK_PRO_LINK_DOWN;
        break;
    case 0x03:
        link = RAZER_DOCK_PRO_LINK_UP;
        break;
    default:
        return;
    }

    if (link == RAZER_DOCK_PRO_LINK_DOWN)
        razer_dock_pro_clear_reported_dpi(shared);

    if (atomic_xchg(&shared->link_state, link) != link)
        schedule_work(&shared->link_work);
}

/*
 * DPI report on EP 0x82 of the Mouse Dock Pro:
 *
 *   05 02 <x_hi> <x_lo> <y_hi> <y_lo> 00 ...
 *
 * Sent by the mouse after a press of its DPI button and on wake from sleep,
 * not on power-on and not when the host sets the DPI.
 */
static void razer_dock_pro_update_dpi(struct razer_dock_pro_shared *shared, const u8 *data)
{
    unsigned short dpi_x = ((unsigned short)data[2] << 8) | data[3];
    unsigned short dpi_y = ((unsigned short)data[4] << 8) | data[5];
    unsigned long flags;
    bool changed;

    spin_lock_irqsave(&shared->nearby_lock, flags);
    changed = !shared->reported_dpi_valid ||
              shared->reported_dpi_x != dpi_x ||
              shared->reported_dpi_y != dpi_y;
    shared->reported_dpi_x = dpi_x;
    shared->reported_dpi_y = dpi_y;
    shared->reported_dpi_valid = true;
    spin_unlock_irqrestore(&shared->nearby_lock, flags);

    if (changed)
        schedule_work(&shared->link_work);
}

static int razer_raw_event(struct hid_device *hdev, struct hid_report *report, u8 *data, int size)
{
    struct razer_accessory_device *device = hid_get_drvdata(hdev);

    if (device->shared && size >= 16 && data[0] == 0x05 && data[1] == 0x37)
        razer_dock_pro_update_nearby(device->shared, data);

    if (device->shared && size >= 3 && data[0] == 0x05 && data[1] == 0x09)
        razer_dock_pro_update_link(device->shared, data[2]);

    if (device->shared && size >= 6 && data[0] == 0x05 && data[1] == 0x02)
        razer_dock_pro_update_dpi(device->shared, data);

    if(size == 16 && data[0] == 0x04) {
        input_report_key(device->input, KEY_PROG1, 0x01);
        input_report_key(device->input, KEY_PROG1, 0x00);
        input_sync(device->input);
        return 1;
    }

    return 0;
}

/**
 * Device ID mapping table
 */
static const struct hid_device_id razer_devices[] = {
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_FIREFLY) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_FIREFLY_HYPERFLUX) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_FIREFLY_V2) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_FIREFLY_V2_PRO) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_EXTENDED) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_GOLIATHUS_CHROMA_3XL) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_STRIDER_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_CORE) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_CORE_X_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_CHROMA_MUG) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_CHROMA_HDK) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_CHROMA_BASE) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_NOMMO_PRO) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_NOMMO_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_KRAKEN_KITTY_EDITION) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_CHROMA_ADDRESSABLE_RGB_CONTROLLER) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_MOUSE_BUNGEE_V3_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_THUNDERBOLT_4_DOCK_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_BASE_STATION_V2_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_CHARGING_PAD_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_MOUSE_DOCK) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_MOUSE_DOCK_PRO) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_MOUSE_DOCK_V2_PRO) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_RAPTOR_27) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_RAPTOR_27_165HZ) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_LAPTOP_STAND_CHROMA_V2) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_LIANLI_O11_DYNAMIC) },
    { HID_USB_DEVICE(USB_VENDOR_ID_RAZER,USB_DEVICE_ID_RAZER_TOMAHAWK_ATX) },
    { 0 }
};

MODULE_DEVICE_TABLE(hid, razer_devices);

/**
 * Describes the contents of the driver
 */
#ifdef CONFIG_PM
/*
 * Link reports sent while the host was suspended are lost, so the cached
 * state may be stale: fall back to the heartbeat and wake pollers so they
 * re-sample.
 */
static int razer_accessory_resume(struct hid_device *hdev)
{
    struct razer_accessory_device *device = hid_get_drvdata(hdev);

    if (device->shared) {
        razer_reset_shared_link_state(device);
        schedule_work(&device->shared->link_work);
    }

    return 0;
}
#endif

static struct hid_driver razer_accessory_driver = {
    .name = "razeraccessory",
    .id_table = razer_devices,
    .match = razer_accessory_match,
    .probe = razer_accessory_probe,
    .remove = razer_accessory_disconnect,
    .raw_event = razer_raw_event,
    .input_mapping = razer_input_mapping,
    .input_configured = razer_input_configured,
#ifdef CONFIG_PM
    .resume = razer_accessory_resume,
    .reset_resume = razer_accessory_resume,
#endif
};

module_hid_driver(razer_accessory_driver);
