/*
 * Copyright 2026 Saketh Reddy <reddy.saketh@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include "fu-device.h"

#define FU_TYPE_FLOSS_DEVICE (fu_floss_device_get_type())
G_DECLARE_DERIVABLE_TYPE(FuFlossDevice, fu_floss_device, FU, FLOSS_DEVICE, FuDevice)

struct _FuFlossDeviceClass {
	FuDeviceClass parent_class;
};

/* Device Information service attributes */
#define FU_FLOSS_DEVICE_UUID_DI_SYSTEM_ID	  "00002a23-0000-1000-8000-00805f9b34fb"
#define FU_FLOSS_DEVICE_UUID_DI_MODEL_NUMBER	  "00002a24-0000-1000-8000-00805f9b34fb"
#define FU_FLOSS_DEVICE_UUID_DI_SERIAL_NUMBER	  "00002a25-0000-1000-8000-00805f9b34fb"
#define FU_FLOSS_DEVICE_UUID_DI_FIRMWARE_REVISION "00002a26-0000-1000-8000-00805f9b34fb"
#define FU_FLOSS_DEVICE_UUID_DI_HARDWARE_REVISION "00002a27-0000-1000-8000-00805f9b34fb"
#define FU_FLOSS_DEVICE_UUID_DI_SOFTWARE_REVISION "00002a28-0000-1000-8000-00805f9b34fb"
#define FU_FLOSS_DEVICE_UUID_DI_MANUFACTURER_NAME "00002a29-0000-1000-8000-00805f9b34fb"
#define FU_FLOSS_DEVICE_UUID_DI_PNP_UID		  "00002a50-0000-1000-8000-00805f9b34fb"

const gchar *
fu_floss_device_get_address(FuFlossDevice *self) G_GNUC_NON_NULL(1);
GByteArray *
fu_floss_device_read(FuFlossDevice *self, const gchar *uuid, GError **error) G_GNUC_NON_NULL(1, 2);
gchar *
fu_floss_device_read_string(FuFlossDevice *self, const gchar *uuid, GError **error)
    G_GNUC_NON_NULL(1, 2);
gboolean
fu_floss_device_write(FuFlossDevice *self, const gchar *uuid, GByteArray *buf, GError **error)
    G_GNUC_NON_NULL(1, 2, 3);
gboolean
fu_floss_device_notify_start(FuFlossDevice *self, const gchar *uuid, GError **error)
    G_GNUC_NON_NULL(1, 2);
gboolean
fu_floss_device_notify_stop(FuFlossDevice *self, const gchar *uuid, GError **error)
    G_GNUC_NON_NULL(1, 2);
