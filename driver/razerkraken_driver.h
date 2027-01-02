/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Copyright (c) 2015 Terri Cain <terri@dolphincorp.co.uk>
 */

#ifndef __HID_RAZER_KRAKEN_H
#define __HID_RAZER_KRAKEN_H

#include <linux/completion.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC 0x0501
#define USB_DEVICE_ID_RAZER_KRAKEN 0x0504 // Codename Rainie
#define USB_DEVICE_ID_RAZER_KRAKEN_CLASSIC_ALT 0x0506
#define USB_DEVICE_ID_RAZER_KRAKEN_V2 0x0510 // Codename Kylie
#define USB_DEVICE_ID_RAZER_KRAKEN_TE 0x0520
#define USB_DEVICE_ID_RAZER_KRAKEN_ULTIMATE 0x0527
#define USB_DEVICE_ID_RAZER_KRAKEN_KITTY_V2 0x0560
#define USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRED 0x056B
#define USB_DEVICE_ID_RAZER_KRAKEN_V4_WIRELESS 0x056C

#define USB_INTERFACE_PROTOCOL_NONE 0

// #define RAZER_KRAKEN_V2_REPORT_LEN ?

struct razer_kraken_v4;

struct razer_kraken_device {
    struct hid_device *hdev;
    struct usb_device *usb_dev; // TODO: remove usages, replace with hdev
    struct mutex lock;
    unsigned char usb_interface_protocol;
    unsigned short usb_pid;
    unsigned short usb_vid;

    // Will be set with the correct address for setting LED mode for each device
    unsigned short led_mode_address;
    unsigned short custom_address;
    unsigned short breathing_address[3];

    char serial[23];
    // 3 Bytes, first byte is whether fw version is collected, 2nd byte is major version, 3rd is minor, should be printed out in hex form as are bcd
    unsigned char firmware_version[3];

    u8 data[33];

    struct razer_kraken_v4 *v4; // Kraken V4 only, NULL otherwise
};

union razer_kraken_effect_byte {
    unsigned char value;
    struct razer_kraken_effect_byte_bits {
        unsigned char on_off_static :1;
        unsigned char single_colour_breathing :1;
        unsigned char spectrum_cycling :1;
        unsigned char sync :1;
        unsigned char two_colour_breathing :1;
        unsigned char three_colour_breathing :1;
    } bits;
};

/*
 * Should wait 15ms per write to EEPROM
 *
 * Report ID:
 *   0x04 - Output ID for memory access
 *   0x05 - Input ID for memory access result
 *
 * Destination:
 *   0x20 - Read data from EEPROM
 *   0x40 - Write data to RAM
 *   0x00 - Read data from RAM
 *
 * Address:
 *   RAM - Both
 *   0x1189 - Custom effect Colour1 Red
 *   0x118A - Custom effect Colour1 Green
 *   0x118B - Custom effect Colour1 Blue
 *   0x118C - Custom effect Colour1 Intensity
 *
 *   RAM - Kylie
 *   0x172D - Set LED Effect, see note 1
 *   0x1741 - Static/Breathing1 Colour1 Red
 *   0x1742 - Static/Breathing1 Colour1 Green
 *   0x1743 - Static/Breathing1 Colour1 Blue
 *   0x1744 - Static/Breathing1 Colour1 Intensity
 *
 *   0x1745 - Breathing2 Colour1 Red
 *   0x1746 - Breathing2 Colour1 Green
 *   0x1747 - Breathing2 Colour1 Blue
 *   0x1748 - Breathing2 Colour1 Intensity
 *   0x1749 - Breathing2 Colour2 Red
 *   0x174A - Breathing2 Colour2 Green
 *   0x174B - Breathing2 Colour2 Blue
 *   0x174C - Breathing2 Colour2 Intensity
 *
 *   0x174D - Breathing3 Colour1 Red
 *   0x174E - Breathing3 Colour1 Green
 *   0x174F - Breathing3 Colour1 Blue
 *   0x1750 - Breathing3 Colour1 Intensity
 *   0x1751 - Breathing3 Colour2 Red
 *   0x1752 - Breathing3 Colour2 Green
 *   0x1753 - Breathing3 Colour2 Blue
 *   0x1754 - Breathing3 Colour2 Intensity
 *   0x1755 - Breathing3 Colour3 Red
 *   0x1756 - Breathing3 Colour3 Green
 *   0x1757 - Breathing3 Colour3 Blue
 *   0x1758 - Breathing3 Colour3 Intensity
 *
 *   RAM - Rainie
 *   0x1008 - Set LED Effect, see note 1
 *   0x15DE - Static/Breathing1 Colour1 Red
 *   0x15DF - Static/Breathing1 Colour1 Green
 *   0x15E0 - Static/Breathing1 Colour1 Blue
 *   0x15E1 - Static/Breathing1 Colour1 Intensity
 *
 *   EEPROM
 *   0x0030 - Firmware version, 2 byted BCD
 *   0x7f00 - Serial Number - 22 Bytes
 *
 *
 * Note 1:
 *   Takes one byte which is a bitfield (0 being the rightmost byte 76543210)
 *     - Bit 0 = LED ON/OFF = 1/0 Static
 *     - Bit 1 = Single Colour Breathing ON/OFF, 1/0
 *     - Bit 2 = Spectrum Cycling
 *     - Bit 3 = Sync = 1
 *     - Bit 4 = 2 Colour breathing ON/OFF = 1/0
 *     - Bit 5 = 3 Colour breathing ON/OFF = 1/0
 *   E.g.
 *    7   6  5  4  3  2  1  0
 *    128 64 32 16 8  4  2  1
 *    =====================================================
 *    0   0  0  0  0  1  0  1 0x05 Spectrum Cycling on
 *
 * Note 2:
 *   Razer Kraken Classic uses 0x1008 for Logo LED on off.
 * */

#define KYLIE_SET_LED_ADDRESS 0x172D
#define RAINIE_SET_LED_ADDRESS 0x1008

#define KYLIE_CUSTOM_ADDRESS_START 0x1189
#define RAINIE_CUSTOM_ADDRESS_START 0x1189

#define KYLIE_BREATHING1_ADDRESS_START 0x1741
#define RAINIE_BREATHING1_ADDRESS_START 0x15DE

#define KYLIE_BREATHING2_ADDRESS_START 0x1745
#define KYLIE_BREATHING3_ADDRESS_START 0x174D

struct razer_kraken_request_report {
    unsigned char report_id;
    unsigned char destination;
    unsigned char length;
    unsigned char addr_h;
    unsigned char addr_l;
    unsigned char arguments[32];
};
static_assert(sizeof(struct razer_kraken_request_report) == 37);

struct razer_kraken_response_report {
    unsigned char report_id;
    unsigned char arguments[36];
};

/*
 * Kraken V4
 *
 * A different protocol from the headsets above: 64 byte output reports with
 * report ID 2, laid out like a short razer_report, and replies as input reports
 * on the interrupt endpoint. Reverse engineered by Adam Honse (CalcProgrammer1),
 * https://github.com/openrazer/openrazer/issues/2298
 * Battery and charging captured by Luigys Toro (desdelinux) for HeadsetControl,
 * https://github.com/Sapd/HeadsetControl/pull/587
 *
 * Commands with class 0 and ID 0 carry in their arguments:
 *   [0] command  [1] 0x01 in replies  [2] parameter length  [3..] parameters
 *
 * Replies have command_id and target set to 0x80 and a crc that leaves out the
 * report ID. Notifications have status 0x0A, and 0x02 in place of the 0x01.
 * The dongle doesn't reply at all while the headset is switched off.
 *
 * Commands with KRAKEN_V4_CMD_STORE set change what the same command without it
 * reads, and are answered with 0x00 if the headset accepted the value. It keeps
 * these settings while it is switched off, and has the same ones on its cable
 * and through its dongle. #2298 only has the commands that write; the ones that
 * read were found on the Kraken V4 Pro,
 * https://github.com/RGBLizard/razer-kraken-v4-pro-linux
 */
#define KRAKEN_V4_REPORT_ID 0x02
#define KRAKEN_V4_TRANSACTION_ID 0x60
#define KRAKEN_V4_LED_COUNT 9
#define KRAKEN_V4_SERIAL_LEN 15
#define KRAKEN_V4_REPLY_TIMEOUT_MS 500
#define KRAKEN_V4_REFRESH_MS 5000
#define KRAKEN_V4_EQ_BANDS 10
#define KRAKEN_V4_EQ_MAX_GAIN 12
#define KRAKEN_V4_SIDETONE_MAX 15
#define KRAKEN_V4_IDLE_MIN_MINUTES 15
#define KRAKEN_V4_IDLE_MAX_MINUTES 60

#define KRAKEN_V4_CMD_SERIAL 0x00
#define KRAKEN_V4_CMD_FIRMWARE 0x02
#define KRAKEN_V4_CMD_EQ_PRESET 0x13
#define KRAKEN_V4_CMD_EQ_BANDS 0x15
#define KRAKEN_V4_CMD_SIDETONE 0x18
#define KRAKEN_V4_CMD_SIDETONE_LEVEL 0x19
#define KRAKEN_V4_CMD_BATTERY 0x21
#define KRAKEN_V4_CMD_CHARGING 0x2A
#define KRAKEN_V4_CMD_IDLE_TIME 0x2C
#define KRAKEN_V4_CMD_STORE 0x80
#define KRAKEN_V4_CMD_EFFECT 0xC0
#define KRAKEN_V4_CMD_BRIGHTNESS 0xC1

#define KRAKEN_V4_EFFECT_WAVE 0x04
#define KRAKEN_V4_EQ_CUSTOM 0xFF

struct razer_kraken_v4_report {
    unsigned char report_id;
    unsigned char status;
    unsigned char transaction_id;
    unsigned char remaining_packets[2];
    unsigned char protocol_type;
    unsigned char data_size;
    unsigned char command_class;
    unsigned char command_id;
    unsigned char target; // 0x80: headset behind the 2.4 GHz dongle, 0x00: cable
    unsigned char arguments[52];
    unsigned char crc; // XOR of bytes 0-61 in requests, 1-61 in replies, 0 in RGB frames
    unsigned char reserved;
};
static_assert(sizeof(struct razer_kraken_v4_report) == 64);

struct razer_kraken_v4 {
    struct razer_kraken_device *device;
    struct razer_kraken_v4_report *request; // DMA safe transmit buffer

    // Shared with raw_event
    spinlock_t reply_lock;
    struct completion reply_done;
    struct razer_kraken_v4_report reply;
    size_t reply_min_len; // Minimum number of parameter bytes required by the reader
    unsigned char reply_command;
    bool reply_wanted;

    // Protected by razer_kraken_device->lock
    unsigned char idle_minutes; // Last known value
    unsigned char brightness;
    bool show_frame; // LEDs show frame[] rather than the wave effect
    unsigned char frame[KRAKEN_V4_LED_COUNT * 3];  // on the LEDs, before brightness
    unsigned char custom[KRAKEN_V4_LED_COUNT * 3]; // written to matrix_custom_frame
    struct delayed_work refresh;

    bool opened;
};

#endif
