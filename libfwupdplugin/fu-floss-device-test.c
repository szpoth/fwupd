/*
 * Copyright 2026 Saketh Reddy <reddy.saketh@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "config.h"

#include <fwupdplugin.h>

#include <string.h>

#include "fu-context-private.h"
#include "fu-device-private.h"

#define FU_FLOSS_DEVICE_TEST_ADDRESS "AA:BB:CC:DD:EE:FF"
#define FU_FLOSS_DEVICE_TEST_UUID    "00cde35c-7062-11eb-9439-0242ac130002"

static FuFlossDevice *
fu_floss_device_test_new(FuContext *ctx)
{
	FuFlossDevice *device;
	g_autoptr(FuDeviceEvent) ev_name = NULL;
	g_autoptr(FuDeviceEvent) ev_vpi = NULL;
	g_autoptr(FuDeviceEvent) ev_uuids = NULL;

	device = g_object_new(FU_TYPE_FLOSS_DEVICE,
			      "context",
			      ctx,
			      "backend-id",
			      FU_FLOSS_DEVICE_TEST_ADDRESS,
			      "address",
			      FU_FLOSS_DEVICE_TEST_ADDRESS,
			      NULL);
	fu_device_add_flag(FU_DEVICE(device), FWUPD_DEVICE_FLAG_EMULATED);
	fu_device_set_fwupd_version(FU_DEVICE(device), PACKAGE_VERSION);

	/* GetRemoteName */
	ev_name = fu_device_event_new("GetRemoteName");
	fu_device_event_set_str(ev_name, "Data", "ACME Mouse");
	fu_device_add_event(FU_DEVICE(device), ev_name);

	/* GetRemoteVendorProductInfo */
	ev_vpi = fu_device_event_new("GetRemoteVendorProductInfo");
	fu_device_event_set_i64(ev_vpi, "VendorId", 0x093A);
	fu_device_event_set_i64(ev_vpi, "ProductId", 0x0274);
	fu_device_event_set_i64(ev_vpi, "Version", 0x0100);
	fu_device_add_event(FU_DEVICE(device), ev_vpi);

	/* GetRemoteUuids */
	ev_uuids = fu_device_event_new("GetRemoteUuids");
	fu_device_event_set_str(ev_uuids,
				"Data",
				"0000180a-0000-1000-8000-00805f9b34fb," FU_FLOSS_DEVICE_TEST_UUID);
	fu_device_add_event(FU_DEVICE(device), ev_uuids);

	return device;
}

/*
 * Test that probing an emulated device builds the same generic BLUETOOTH
 * instance IDs as FuBluezDevice, so that existing quirks match too.
 */
static void
fu_floss_device_probe_func(void)
{
	gboolean ret;
	g_autoptr(FuContext) ctx = fu_context_new();
	g_autoptr(FuFlossDevice) device = NULL;
	g_autoptr(GError) error = NULL;

	/* load quirks */
	ret = fu_context_load_quirks(ctx, FU_QUIRKS_LOAD_FLAG_NO_CACHE, &error);
	g_assert_no_error(error);
	g_assert_true(ret);

	device = fu_floss_device_test_new(ctx);
	ret = fu_device_probe(FU_DEVICE(device), &error);
	g_assert_no_error(error);
	g_assert_true(ret);

	/* the address is the logical ID */
	g_assert_cmpstr(fu_floss_device_get_address(device), ==, FU_FLOSS_DEVICE_TEST_ADDRESS);
	g_assert_cmpstr(fu_device_get_logical_id(FU_DEVICE(device)),
			==,
			FU_FLOSS_DEVICE_TEST_ADDRESS);

	/* from GetRemoteName */
	g_assert_cmpstr(fu_device_get_name(FU_DEVICE(device)), ==, "ACME Mouse");

	/* from GetRemoteVendorProductInfo */
	g_assert_cmpint(fu_device_get_vid(FU_DEVICE(device)), ==, 0x093A);
	g_assert_cmpint(fu_device_get_pid(FU_DEVICE(device)), ==, 0x0274);
	g_assert_cmpstr(fu_device_get_version(FU_DEVICE(device)), ==, "1.0");
	g_assert_true(fu_device_has_instance_id(FU_DEVICE(device),
						"BLUETOOTH\\VID_093A",
						FU_DEVICE_INSTANCE_FLAG_QUIRKS));
	g_assert_true(fu_device_has_instance_id(FU_DEVICE(device),
						"BLUETOOTH\\VID_093A&PID_0274",
						FU_DEVICE_INSTANCE_FLAG_VISIBLE));

	/* from GetRemoteUuids */
	g_assert_true(fu_device_has_instance_id(FU_DEVICE(device),
						"BLUETOOTH\\GATT_" FU_FLOSS_DEVICE_TEST_UUID,
						FU_DEVICE_INSTANCE_FLAG_QUIRKS));
}

/*
 * Test reading and writing GATT characteristics using the event store, as
 * used when emulating devices end-to-end.
 */
static void
fu_floss_device_read_write_func(void)
{
	gboolean ret;
	const guint8 fw_version[] = {'1', '.', '2', '.', '3'};
	const guint8 payload[] = {0x01, 0x02, 0x03, 0x04};
	g_autofree gchar *str = NULL;
	g_autoptr(FuContext) ctx = fu_context_new();
	g_autoptr(FuFlossDevice) device = NULL;
	g_autoptr(FuDeviceEvent) ev_read = NULL;
	g_autoptr(FuDeviceEvent) ev_read2 = NULL;
	g_autoptr(FuDeviceEvent) ev_write = NULL;
	g_autoptr(GByteArray) buf_read = NULL;
	g_autoptr(GByteArray) buf_write = g_byte_array_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(GError) error_missing = NULL;

	device = fu_floss_device_test_new(ctx);

	/* Read:Uuid=, once for each expected read */
	ev_read = fu_device_event_new("Read:Uuid=" FU_FLOSS_DEVICE_TEST_UUID);
	fu_device_event_set_data(ev_read, "Data", fw_version, sizeof(fw_version));
	fu_device_add_event(FU_DEVICE(device), ev_read);
	ev_read2 = fu_device_event_new("Read:Uuid=" FU_FLOSS_DEVICE_TEST_UUID);
	fu_device_event_set_data(ev_read2, "Data", fw_version, sizeof(fw_version));
	fu_device_add_event(FU_DEVICE(device), ev_read2);

	/* Write:Uuid= */
	ev_write = fu_device_event_new("Write:Uuid=" FU_FLOSS_DEVICE_TEST_UUID
				       ",Data=AQIDBA==,Length=0x4");
	fu_device_add_event(FU_DEVICE(device), ev_write);

	/* read back the data */
	buf_read = fu_floss_device_read(device, FU_FLOSS_DEVICE_TEST_UUID, &error);
	g_assert_no_error(error);
	g_assert_nonnull(buf_read);
	g_assert_cmpint(buf_read->len, ==, sizeof(fw_version));
	g_assert_cmpint(memcmp(buf_read->data, fw_version, sizeof(fw_version)), ==, 0);

	/* ...also as a string */
	str = fu_floss_device_read_string(device, FU_FLOSS_DEVICE_TEST_UUID, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(str, ==, "1.2.3");

	/* the expected write */
	g_byte_array_append(buf_write, payload, sizeof(payload));
	ret = fu_floss_device_write(device, FU_FLOSS_DEVICE_TEST_UUID, buf_write, &error);
	g_assert_no_error(error);
	g_assert_true(ret);

	/* an unexpected write has to fail */
	ret = fu_floss_device_write(device,
				    "0000fe59-0000-1000-8000-00805f9b34fb",
				    buf_write,
				    &error_missing);
	g_assert_false(ret);
	g_assert_nonnull(error_missing);
}

/*
 * Test that the device state round-trips the JSON emulation format.
 */
static void
fu_floss_device_json_func(void)
{
	gboolean ret;
	g_autofree gchar *str = NULL;
	g_autoptr(FuContext) ctx = fu_context_new();
	g_autoptr(FuFlossDevice) device = NULL;
	g_autoptr(FuFlossDevice) device_new = NULL;
	g_autoptr(FwupdJsonNode) json_node = NULL;
	g_autoptr(FwupdJsonObject) json_obj = fwupd_json_object_new();
	g_autoptr(FwupdJsonObject) json_obj_new = NULL;
	g_autoptr(FwupdJsonParser) json_parser = fwupd_json_parser_new();
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) json = NULL;

	/* load quirks */
	ret = fu_context_load_quirks(ctx, FU_QUIRKS_LOAD_FLAG_NO_CACHE, &error);
	g_assert_no_error(error);
	g_assert_true(ret);

	device = fu_floss_device_test_new(ctx);
	ret = fu_device_probe(FU_DEVICE(device), &error);
	g_assert_no_error(error);
	g_assert_true(ret);

	fu_device_add_json(FU_DEVICE(device), json_obj, FWUPD_CODEC_FLAG_NONE);
	json = fwupd_json_object_to_string(json_obj, FWUPD_JSON_EXPORT_FLAG_INDENT);
	g_assert_nonnull(json);
	g_assert_nonnull(g_strstr_len(json->str, -1, "FuFlossDevice"));
	g_assert_nonnull(g_strstr_len(json->str, -1, FU_FLOSS_DEVICE_TEST_ADDRESS));

	fwupd_json_parser_set_max_depth(json_parser, 10);
	fwupd_json_parser_set_max_items(json_parser, 1000);
	fwupd_json_parser_set_max_quoted(json_parser, 100000);
	json_node = fwupd_json_parser_load_from_data(json_parser,
						     json->str,
						     FWUPD_JSON_LOAD_FLAG_NONE,
						     &error);
	g_assert_no_error(error);
	g_assert_nonnull(json_node);
	json_obj_new = fwupd_json_node_get_object(json_node, &error);
	g_assert_no_error(error);
	g_assert_nonnull(json_obj_new);
	device_new = g_object_new(FU_TYPE_FLOSS_DEVICE, "context", ctx, NULL);
	ret = fu_device_from_json(FU_DEVICE(device_new), json_obj_new, &error);
	g_assert_no_error(error);
	g_assert_true(ret);
	g_assert_cmpstr(fu_floss_device_get_address(device_new), ==, FU_FLOSS_DEVICE_TEST_ADDRESS);
	g_assert_cmpstr(fu_device_get_logical_id(FU_DEVICE(device_new)),
			==,
			FU_FLOSS_DEVICE_TEST_ADDRESS);
	g_assert_cmpstr(fu_device_get_name(FU_DEVICE(device_new)), ==, "ACME Mouse");

	/* something sane */
	str = fu_device_to_string(FU_DEVICE(device_new));
	g_assert_nonnull(str);
}

int
main(int argc, char **argv)
{
	(void)g_setenv("G_TEST_SRCDIR", SRCDIR, FALSE);
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/fwupd/floss-device{probe}", fu_floss_device_probe_func);
	g_test_add_func("/fwupd/floss-device{read-write}", fu_floss_device_read_write_func);
	g_test_add_func("/fwupd/floss-device{json}", fu_floss_device_json_func);
	return g_test_run();
}
