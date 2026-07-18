/*
 * Copyright 2026 Saketh Reddy <reddy.saketh@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#define G_LOG_DOMAIN "FuFlossDevice"

#include "config.h"

#include "fu-dump.h"
#include "fu-floss-device.h"

#define FU_FLOSS_DEVICE_TIMEOUT 15000 /* ms */

/* org.chromium.bluetooth enum values */
#define FU_FLOSS_DEVICE_GATT_STATUS_SUCCESS	0
#define FU_FLOSS_DEVICE_BT_TRANSPORT_AUTO	0
#define FU_FLOSS_DEVICE_LE_PHY_1M		1
#define FU_FLOSS_DEVICE_GATT_WRITE_TYPE_NO_RSP	1
#define FU_FLOSS_DEVICE_GATT_WRITE_TYPE_WRITE	2
#define FU_FLOSS_DEVICE_AUTH_REQ_NONE		0
#define FU_FLOSS_DEVICE_WRITE_REQUEST_STATUS_OK 0

/**
 * FuFlossDevice:
 *
 * A Bluetooth device managed by the Floss daemon, as used on ChromeOS.
 *
 * The Floss D-Bus API is callback-based: results of GATT operations are
 * delivered as method calls on an object exported by the client. This
 * object type hides that detail and provides synchronous methods to read
 * and write GATT characteristics by UUID.
 *
 * See also: [class@FuDevice]
 */

typedef struct {
	GDBusProxy *proxy;	/* org.chromium.bluetooth.Bluetooth */
	GDBusProxy *proxy_gatt; /* org.chromium.bluetooth.BluetoothGatt */
	gchar *address;
	gchar *callback_path;
	guint registration_id;
	gint32 client_id;
	GPtrArray *uuids; /* element-type FuFlossDeviceUuidItem */
	struct _FuFlossDeviceOp *op;
} FuFlossDevicePrivate;

typedef struct {
	gchar *uuid;
	gint32 handle;
	guint32 write_type;
} FuFlossDeviceUuidItem;

typedef enum {
	FU_FLOSS_DEVICE_OP_KIND_CLIENT_REGISTERED,
	FU_FLOSS_DEVICE_OP_KIND_CONNECTION_STATE,
	FU_FLOSS_DEVICE_OP_KIND_SEARCH_COMPLETE,
	FU_FLOSS_DEVICE_OP_KIND_CHARACTERISTIC_READ,
	FU_FLOSS_DEVICE_OP_KIND_CHARACTERISTIC_WRITE,
} FuFlossDeviceOpKind;

/* a synchronous GATT operation waiting for a daemon callback */
typedef struct _FuFlossDeviceOp {
	FuFlossDeviceOpKind kind;
	GMainLoop *loop;
	guint timeout_id;
	gboolean done;
	gint32 status;
	gint32 client_id;
	gint32 handle;
	gboolean connected;
	GByteArray *value;
	GVariant *services;
} FuFlossDeviceOp;

enum { PROP_0, PROP_PROXY, PROP_PROXY_GATT, PROP_ADDRESS, PROP_LAST };

enum { SIGNAL_CHANGED, SIGNAL_LAST };

static guint signals[SIGNAL_LAST] = {0};

G_DEFINE_TYPE_WITH_PRIVATE(FuFlossDevice, fu_floss_device, FU_TYPE_DEVICE)

#define GET_PRIVATE(o) (fu_floss_device_get_instance_private(o))

static void
fu_floss_device_uuid_item_free(FuFlossDeviceUuidItem *item)
{
	g_free(item->uuid);
	g_free(item);
}

static void
fu_floss_device_add_uuid_handle(FuFlossDevice *self,
				const gchar *uuid,
				gint32 handle,
				guint32 write_type)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	FuFlossDeviceUuidItem *item;

	g_return_if_fail(FU_IS_FLOSS_DEVICE(self));
	g_return_if_fail(uuid != NULL);

	item = g_new0(FuFlossDeviceUuidItem, 1);
	item->uuid = g_strdup(uuid);
	item->handle = handle;
	item->write_type = write_type;
	g_ptr_array_add(priv->uuids, item);
}

static FuFlossDeviceUuidItem *
fu_floss_device_get_uuid_item(FuFlossDevice *self, const gchar *uuid, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	for (guint i = 0; i < priv->uuids->len; i++) {
		FuFlossDeviceUuidItem *item = g_ptr_array_index(priv->uuids, i);
		if (g_strcmp0(item->uuid, uuid) == 0)
			return item;
	}
	g_set_error(error, FWUPD_ERROR, FWUPD_ERROR_NOT_SUPPORTED, "UUID %s not supported", uuid);
	return NULL;
}

static FuFlossDeviceUuidItem *
fu_floss_device_get_uuid_item_by_handle(FuFlossDevice *self, gint32 handle)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	for (guint i = 0; i < priv->uuids->len; i++) {
		FuFlossDeviceUuidItem *item = g_ptr_array_index(priv->uuids, i);
		if (item->handle == handle)
			return item;
	}
	return NULL;
}

/*
 * Floss marshals Rust enums as UINT32 and most integers as INT32; be
 * forgiving about the exact integer type to survive ABI drift.
 */
static gboolean
fu_floss_device_variant_to_int32(GVariant *value, gint32 *out)
{
	if (g_variant_is_of_type(value, G_VARIANT_TYPE_INT32)) {
		*out = g_variant_get_int32(value);
		return TRUE;
	}
	if (g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32)) {
		*out = (gint32)g_variant_get_uint32(value);
		return TRUE;
	}
	if (g_variant_is_of_type(value, G_VARIANT_TYPE_UINT16)) {
		*out = g_variant_get_uint16(value);
		return TRUE;
	}
	if (g_variant_is_of_type(value, G_VARIANT_TYPE_INT16)) {
		*out = g_variant_get_int16(value);
		return TRUE;
	}
	if (g_variant_is_of_type(value, G_VARIANT_TYPE_BYTE)) {
		*out = g_variant_get_byte(value);
		return TRUE;
	}
	return FALSE;
}

static gboolean
fu_floss_device_variant_get_child_int32(GVariant *parameters, gsize idx, gint32 *out)
{
	g_autoptr(GVariant) child = NULL;

	if (idx >= g_variant_n_children(parameters))
		return FALSE;
	child = g_variant_get_child_value(parameters, idx);
	return fu_floss_device_variant_to_int32(child, out);
}

static gboolean
fu_floss_device_variant_lookup_int32(GVariant *dict, const gchar *key, gint32 *out)
{
	g_autoptr(GVariant) value = g_variant_lookup_value(dict, key, NULL);
	if (value == NULL)
		return FALSE;
	return fu_floss_device_variant_to_int32(value, out);
}

/* Floss marshals UUIDs as an array of 16 bytes in big endian order */
static gchar *
fu_floss_device_uuid_from_variant(GVariant *value, GError **error)
{
	gsize bufsz = 0;
	const guint8 *buf;

	if (!g_variant_is_of_type(value, G_VARIANT_TYPE_BYTESTRING)) {
		g_set_error_literal(error,
				    FWUPD_ERROR,
				    FWUPD_ERROR_INVALID_DATA,
				    "UUID was not a byte array");
		return NULL;
	}
	buf = g_variant_get_fixed_array(value, &bufsz, sizeof(guint8));
	if (bufsz != 16) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "UUID was 0x%x bytes, expected 0x10",
			    (guint)bufsz);
		return NULL;
	}
	return fwupd_guid_to_string((const fwupd_guid_t *)buf, FWUPD_GUID_FLAG_NONE);
}

/* the BluetoothDevice struct is marshaled as {'address': <'…'>, 'name': <'…'>} */
static GVariant *
fu_floss_device_build_remote_device_arg(FuFlossDevice *self)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	GVariantBuilder builder;

	g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&builder, "{sv}", "address", g_variant_new_string(priv->address));
	g_variant_builder_add(&builder,
			      "{sv}",
			      "name",
			      g_variant_new_string(fu_device_get_name(FU_DEVICE(self)) != NULL
						       ? fu_device_get_name(FU_DEVICE(self))
						       : ""));
	return g_variant_new("(a{sv})", &builder);
}

static gchar *
fu_floss_device_get_remote_name(FuFlossDevice *self, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	FuDeviceEvent *event = NULL;
	const gchar *event_id = "GetRemoteName";
	const gchar *tmp = NULL;
	g_autoptr(GVariant) val = NULL;

	/* emulated */
	if (fu_device_has_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_EMULATED)) {
		event = fu_device_load_event(FU_DEVICE(self), event_id, error);
		if (event == NULL)
			return NULL;
		if (!fu_device_event_check_error(event, error))
			return NULL;
		tmp = fu_device_event_get_str(event, "Data", error);
		if (tmp == NULL)
			return NULL;
		return g_strdup(tmp);
	}

	/* save */
	if (fu_context_has_flag(fu_device_get_context(FU_DEVICE(self)),
				FU_CONTEXT_FLAG_SAVE_EVENTS))
		event = fu_device_save_event(FU_DEVICE(self), event_id);

	val = g_dbus_proxy_call_sync(priv->proxy,
				     "GetRemoteName",
				     fu_floss_device_build_remote_device_arg(self),
				     G_DBUS_CALL_FLAGS_NONE,
				     -1,
				     NULL,
				     error);
	if (val == NULL) {
		g_prefix_error_literal(error, "failed to call GetRemoteName: ");
		return NULL;
	}
	if (!g_variant_is_of_type(val, G_VARIANT_TYPE("(s)"))) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "GetRemoteName returned %s, expected (s)",
			    g_variant_get_type_string(val));
		return NULL;
	}
	g_variant_get(val, "(&s)", &tmp);

	/* save response */
	if (event != NULL)
		fu_device_event_set_str(event, "Data", tmp);

	/* success */
	return g_strdup(tmp);
}

/* mirror FuBluezDevice so that existing BLUETOOTH\VID_xxxx&PID_xxxx quirks match */
static void
fu_floss_device_set_vendor_product(FuFlossDevice *self, guint16 vid, guint16 pid, guint16 rev)
{
	if (vid != 0x0) {
		fu_device_set_vid(FU_DEVICE(self), vid);
		fu_device_add_instance_u16(FU_DEVICE(self), "VID", vid);
	}
	if (pid != 0x0) {
		fu_device_set_pid(FU_DEVICE(self), pid);
		fu_device_add_instance_u16(FU_DEVICE(self), "PID", pid);
	}
	fu_device_add_instance_u16(FU_DEVICE(self), "REV", rev);
	fu_device_build_instance_id_full(FU_DEVICE(self),
					 FU_DEVICE_INSTANCE_FLAG_GENERIC |
					     FU_DEVICE_INSTANCE_FLAG_QUIRKS,
					 NULL,
					 "BLUETOOTH",
					 "VID",
					 NULL);
	fu_device_build_instance_id_full(FU_DEVICE(self),
					 FU_DEVICE_INSTANCE_FLAG_GENERIC |
					     FU_DEVICE_INSTANCE_FLAG_VISIBLE |
					     FU_DEVICE_INSTANCE_FLAG_QUIRKS,
					 NULL,
					 "BLUETOOTH",
					 "VID",
					 "PID",
					 NULL);
	if (fu_device_has_private_flag(FU_DEVICE(self),
				       FU_DEVICE_PRIVATE_FLAG_ADD_INSTANCE_ID_REV)) {
		fu_device_build_instance_id_full(FU_DEVICE(self),
						 FU_DEVICE_INSTANCE_FLAG_GENERIC |
						     FU_DEVICE_INSTANCE_FLAG_VISIBLE |
						     FU_DEVICE_INSTANCE_FLAG_QUIRKS,
						 NULL,
						 "BLUETOOTH",
						 "VID",
						 "PID",
						 "REV",
						 NULL);
	}

	/* set vendor ID */
	if (vid != 0x0) {
		g_autofree gchar *vendor_id = g_strdup_printf("%04X", vid);
		fu_device_build_vendor_id(FU_DEVICE(self), "BLUETOOTH", vendor_id); /* compat */
		fu_device_build_vendor_id_u16(FU_DEVICE(self), "BLUETOOTH", vid);
	}

	/* set version if the revision has been set */
	if (rev != 0x0 &&
	    fu_device_get_version_format(FU_DEVICE(self)) == FWUPD_VERSION_FORMAT_UNKNOWN &&
	    !fu_device_has_private_flag(FU_DEVICE(self),
					FU_DEVICE_PRIVATE_FLAG_NO_GENERIC_VERSION)) {
		fu_device_set_version_format(FU_DEVICE(self), FWUPD_VERSION_FORMAT_BCD);
		fu_device_set_version_raw(FU_DEVICE(self), rev);
	}
}

static gboolean
fu_floss_device_ensure_vendor_product_info(FuFlossDevice *self, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	FuDeviceEvent *event = NULL;
	const gchar *event_id = "GetRemoteVendorProductInfo";
	gint32 vid = 0;
	gint32 pid = 0;
	gint32 rev = 0;
	g_autoptr(GVariant) val = NULL;
	g_autoptr(GVariant) dict = NULL;

	/* emulated */
	if (fu_device_has_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_EMULATED)) {
		gint64 vid64;
		gint64 pid64;
		gint64 rev64;
		g_autoptr(GError) error_vid = NULL;
		g_autoptr(GError) error_pid = NULL;
		g_autoptr(GError) error_rev = NULL;

		event = fu_device_load_event(FU_DEVICE(self), event_id, error);
		if (event == NULL)
			return FALSE;
		if (!fu_device_event_check_error(event, error))
			return FALSE;
		vid64 = fu_device_event_get_i64(event, "VendorId", &error_vid);
		if (error_vid != NULL) {
			g_propagate_error(error, g_steal_pointer(&error_vid));
			return FALSE;
		}
		pid64 = fu_device_event_get_i64(event, "ProductId", &error_pid);
		if (error_pid != NULL) {
			g_propagate_error(error, g_steal_pointer(&error_pid));
			return FALSE;
		}
		rev64 = fu_device_event_get_i64(event, "Version", &error_rev);
		if (error_rev != NULL) {
			g_propagate_error(error, g_steal_pointer(&error_rev));
			return FALSE;
		}
		fu_floss_device_set_vendor_product(self,
						   (guint16)vid64,
						   (guint16)pid64,
						   (guint16)rev64);
		return TRUE;
	}

	/* save */
	if (fu_context_has_flag(fu_device_get_context(FU_DEVICE(self)),
				FU_CONTEXT_FLAG_SAVE_EVENTS))
		event = fu_device_save_event(FU_DEVICE(self), event_id);

	val = g_dbus_proxy_call_sync(priv->proxy,
				     "GetRemoteVendorProductInfo",
				     fu_floss_device_build_remote_device_arg(self),
				     G_DBUS_CALL_FLAGS_NONE,
				     -1,
				     NULL,
				     error);
	if (val == NULL) {
		g_prefix_error_literal(error, "failed to call GetRemoteVendorProductInfo: ");
		return FALSE;
	}
	if (!g_variant_is_of_type(val, G_VARIANT_TYPE("(a{sv})"))) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "GetRemoteVendorProductInfo returned %s, expected (a{sv})",
			    g_variant_get_type_string(val));
		return FALSE;
	}
	dict = g_variant_get_child_value(val, 0);
	if (!fu_floss_device_variant_lookup_int32(dict, "vendor_id", &vid))
		g_debug("no vendor_id for %s", priv->address);
	if (!fu_floss_device_variant_lookup_int32(dict, "product_id", &pid))
		g_debug("no product_id for %s", priv->address);
	if (!fu_floss_device_variant_lookup_int32(dict, "version", &rev))
		g_debug("no version for %s", priv->address);

	/* save response */
	if (event != NULL) {
		fu_device_event_set_i64(event, "VendorId", vid);
		fu_device_event_set_i64(event, "ProductId", pid);
		fu_device_event_set_i64(event, "Version", rev);
	}

	fu_floss_device_set_vendor_product(self, (guint16)vid, (guint16)pid, (guint16)rev);

	/* success */
	return TRUE;
}

static gboolean
fu_floss_device_add_service_uuid(FuFlossDevice *self, const gchar *uuid, GError **error)
{
	fu_device_add_instance_str(FU_DEVICE(self), "GATT", uuid);
	if (!fu_device_build_instance_id_full(FU_DEVICE(self),
					      FU_DEVICE_INSTANCE_FLAG_QUIRKS,
					      error,
					      "BLUETOOTH",
					      "GATT",
					      NULL)) {
		g_prefix_error(error, "failed to register %s service: ", uuid);
		return FALSE;
	}
	return TRUE;
}

static gboolean
fu_floss_device_ensure_remote_uuids(FuFlossDevice *self, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	FuDeviceEvent *event = NULL;
	const gchar *event_id = "GetRemoteUuids";
	g_autoptr(GVariant) val = NULL;
	g_autoptr(GVariant) uuids = NULL;
	g_autoptr(GPtrArray) uuid_strs = g_ptr_array_new_with_free_func(g_free);

	/* emulated */
	if (fu_device_has_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_EMULATED)) {
		const gchar *tmp;
		g_auto(GStrv) split = NULL;

		event = fu_device_load_event(FU_DEVICE(self), event_id, error);
		if (event == NULL)
			return FALSE;
		if (!fu_device_event_check_error(event, error))
			return FALSE;
		tmp = fu_device_event_get_str(event, "Data", error);
		if (tmp == NULL)
			return FALSE;
		split = g_strsplit(tmp, ",", -1);
		for (guint i = 0; split[i] != NULL; i++) {
			if (split[i][0] == '\0')
				continue;
			if (!fu_floss_device_add_service_uuid(self, split[i], error))
				return FALSE;
		}
		return TRUE;
	}

	/* save */
	if (fu_context_has_flag(fu_device_get_context(FU_DEVICE(self)),
				FU_CONTEXT_FLAG_SAVE_EVENTS))
		event = fu_device_save_event(FU_DEVICE(self), event_id);

	val = g_dbus_proxy_call_sync(priv->proxy,
				     "GetRemoteUuids",
				     fu_floss_device_build_remote_device_arg(self),
				     G_DBUS_CALL_FLAGS_NONE,
				     -1,
				     NULL,
				     error);
	if (val == NULL) {
		g_prefix_error_literal(error, "failed to call GetRemoteUuids: ");
		return FALSE;
	}
	if (!g_variant_is_of_type(val, G_VARIANT_TYPE("(aay)"))) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "GetRemoteUuids returned %s, expected (aay)",
			    g_variant_get_type_string(val));
		return FALSE;
	}
	uuids = g_variant_get_child_value(val, 0);
	for (gsize i = 0; i < g_variant_n_children(uuids); i++) {
		g_autofree gchar *uuid = NULL;
		g_autoptr(GVariant) child = g_variant_get_child_value(uuids, i);

		uuid = fu_floss_device_uuid_from_variant(child, error);
		if (uuid == NULL)
			return FALSE;
		if (!fu_floss_device_add_service_uuid(self, uuid, error))
			return FALSE;
		g_ptr_array_add(uuid_strs, g_steal_pointer(&uuid));
	}

	/* save response */
	if (event != NULL) {
		g_autofree gchar *joined = NULL;
		g_ptr_array_add(uuid_strs, NULL);
		joined = g_strjoinv(",", (gchar **)uuid_strs->pdata);
		fu_device_event_set_str(event, "Data", joined);
	}

	/* success */
	return TRUE;
}

static gboolean
fu_floss_device_probe(FuDevice *device, GError **error)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(device);
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	g_autofree gchar *name = NULL;
	g_autoptr(GError) error_name = NULL;

	/* sanity check */
	if (priv->address == NULL) {
		g_set_error_literal(error,
				    FWUPD_ERROR,
				    FWUPD_ERROR_NOT_SUPPORTED,
				    "no address set");
		return FALSE;
	}
	if (!fu_device_has_flag(device, FWUPD_DEVICE_FLAG_EMULATED) && priv->proxy == NULL) {
		g_set_error_literal(error, FWUPD_ERROR, FWUPD_ERROR_NOT_SUPPORTED, "no proxy set");
		return FALSE;
	}
	fu_device_set_logical_id(device, priv->address);
	if (priv->proxy != NULL)
		fu_device_set_physical_id(device, g_dbus_proxy_get_object_path(priv->proxy));

	/* the name is optional */
	name = fu_floss_device_get_remote_name(self, &error_name);
	if (name == NULL) {
		g_debug("failed to get remote name: %s", error_name->message);
	} else if (name[0] != '\0') {
		fu_device_set_name(device, name);
		fu_device_add_instance_str(device, "NAME", name);
		fu_device_build_instance_id_full(device,
						 FU_DEVICE_INSTANCE_FLAG_VISIBLE |
						     FU_DEVICE_INSTANCE_FLAG_QUIRKS,
						 NULL,
						 "BLUETOOTH",
						 "NAME",
						 NULL);
	}

	/* add the generated BLUETOOTH\VID_xxxx&PID_xxxx instance IDs */
	if (!fu_floss_device_ensure_vendor_product_info(self, error))
		return FALSE;

	/* register the device by each advertised service UUID */
	return fu_floss_device_ensure_remote_uuids(self, error);
}

/* synchronous operation helpers */

static void
fu_floss_device_op_free(FuFlossDeviceOp *op)
{
	if (op->timeout_id != 0)
		g_source_remove(op->timeout_id);
	if (op->loop != NULL)
		g_main_loop_unref(op->loop);
	if (op->value != NULL)
		g_byte_array_unref(op->value);
	if (op->services != NULL)
		g_variant_unref(op->services);
	g_free(op);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FuFlossDeviceOp, fu_floss_device_op_free)

static FuFlossDeviceOp *
fu_floss_device_op_new(FuFlossDeviceOpKind kind)
{
	FuFlossDeviceOp *op = g_new0(FuFlossDeviceOp, 1);
	op->kind = kind;
	op->status = -1;
	op->loop = g_main_loop_new(NULL, FALSE);
	return op;
}

static void
fu_floss_device_op_complete(FuFlossDeviceOp *op)
{
	op->done = TRUE;
	g_main_loop_quit(op->loop);
}

static gboolean
fu_floss_device_op_timeout_cb(gpointer user_data)
{
	FuFlossDeviceOp *op = (FuFlossDeviceOp *)user_data;
	op->timeout_id = 0;
	g_main_loop_quit(op->loop);
	return G_SOURCE_REMOVE;
}

static gboolean
fu_floss_device_op_wait(FuFlossDevice *self, FuFlossDeviceOp *op, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	op->timeout_id = g_timeout_add(FU_FLOSS_DEVICE_TIMEOUT, fu_floss_device_op_timeout_cb, op);
	if (!op->done)
		g_main_loop_run(op->loop);
	priv->op = NULL;
	if (!op->done) {
		g_set_error_literal(error,
				    FWUPD_ERROR,
				    FWUPD_ERROR_TIMED_OUT,
				    "timed out waiting for GATT callback");
		return FALSE;
	}
	if (op->status != FU_FLOSS_DEVICE_GATT_STATUS_SUCCESS) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INTERNAL,
			    "GATT operation failed with status 0x%x",
			    (guint)op->status);
		return FALSE;
	}
	return TRUE;
}

/* incoming method calls from the Floss daemon on our exported callback object */
static void
fu_floss_device_method_call(GDBusConnection *connection,
			    const gchar *sender,
			    const gchar *object_path,
			    const gchar *interface_name,
			    const gchar *method_name,
			    GVariant *parameters,
			    GDBusMethodInvocation *invocation,
			    gpointer user_data)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(user_data);
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	FuFlossDeviceOp *op = priv->op;

	if (g_strcmp0(method_name, "OnClientRegistered") == 0) {
		gint32 status = -1;
		gint32 client_id = 0;
		if (fu_floss_device_variant_get_child_int32(parameters, 0, &status) &&
		    fu_floss_device_variant_get_child_int32(parameters, 1, &client_id) &&
		    op != NULL && op->kind == FU_FLOSS_DEVICE_OP_KIND_CLIENT_REGISTERED) {
			op->status = status;
			op->client_id = client_id;
			fu_floss_device_op_complete(op);
		}
	} else if (g_strcmp0(method_name, "OnClientConnectionState") == 0) {
		gint32 status = -1;
		gint32 client_id = 0;
		gboolean connected = FALSE;
		g_autoptr(GVariant) child = NULL;

		if (g_variant_n_children(parameters) >= 3) {
			child = g_variant_get_child_value(parameters, 2);
			if (g_variant_is_of_type(child, G_VARIANT_TYPE_BOOLEAN))
				connected = g_variant_get_boolean(child);
		}
		if (fu_floss_device_variant_get_child_int32(parameters, 0, &status) &&
		    fu_floss_device_variant_get_child_int32(parameters, 1, &client_id)) {
			if (op != NULL && op->kind == FU_FLOSS_DEVICE_OP_KIND_CONNECTION_STATE &&
			    client_id == priv->client_id) {
				op->status = status;
				op->connected = connected;
				fu_floss_device_op_complete(op);
			} else if (!connected) {
				g_debug("GATT client 0x%x disconnected from %s",
					(guint)client_id,
					priv->address);
			}
		}
	} else if (g_strcmp0(method_name, "OnSearchComplete") == 0) {
		gint32 status = -1;
		if (fu_floss_device_variant_get_child_int32(parameters, 2, &status) && op != NULL &&
		    op->kind == FU_FLOSS_DEVICE_OP_KIND_SEARCH_COMPLETE) {
			op->status = status;
			op->services = g_variant_get_child_value(parameters, 1);
			fu_floss_device_op_complete(op);
		}
	} else if (g_strcmp0(method_name, "OnCharacteristicRead") == 0) {
		gint32 status = -1;
		gint32 handle = 0;
		if (fu_floss_device_variant_get_child_int32(parameters, 1, &status) &&
		    fu_floss_device_variant_get_child_int32(parameters, 2, &handle) && op != NULL &&
		    op->kind == FU_FLOSS_DEVICE_OP_KIND_CHARACTERISTIC_READ &&
		    op->handle == handle) {
			g_autoptr(GVariant) value = g_variant_get_child_value(parameters, 3);
			if (g_variant_is_of_type(value, G_VARIANT_TYPE_BYTESTRING)) {
				gsize bufsz = 0;
				const guint8 *buf =
				    g_variant_get_fixed_array(value, &bufsz, sizeof(guint8));
				op->value = g_byte_array_new();
				g_byte_array_append(op->value, buf, bufsz);
			}
			op->status = status;
			fu_floss_device_op_complete(op);
		}
	} else if (g_strcmp0(method_name, "OnCharacteristicWrite") == 0) {
		gint32 status = -1;
		gint32 handle = 0;
		if (fu_floss_device_variant_get_child_int32(parameters, 1, &status) &&
		    fu_floss_device_variant_get_child_int32(parameters, 2, &handle) && op != NULL &&
		    op->kind == FU_FLOSS_DEVICE_OP_KIND_CHARACTERISTIC_WRITE &&
		    op->handle == handle) {
			op->status = status;
			fu_floss_device_op_complete(op);
		}
	} else if (g_strcmp0(method_name, "OnNotify") == 0) {
		gint32 handle = 0;
		if (fu_floss_device_variant_get_child_int32(parameters, 1, &handle)) {
			FuFlossDeviceUuidItem *item =
			    fu_floss_device_get_uuid_item_by_handle(self, handle);
			g_autoptr(GVariant) value = g_variant_get_child_value(parameters, 2);
			if (item != NULL &&
			    g_variant_is_of_type(value, G_VARIANT_TYPE_BYTESTRING)) {
				gsize bufsz = 0;
				const guint8 *buf =
				    g_variant_get_fixed_array(value, &bufsz, sizeof(guint8));
				g_autoptr(GBytes) bytes = g_bytes_new(buf, bufsz);
				g_signal_emit(self, signals[SIGNAL_CHANGED], 0, item->uuid, bytes);
			}
		}
	} else {
		g_debug("ignoring %s", method_name);
	}

	/* all callback methods are void */
	g_dbus_method_invocation_return_value(invocation, NULL);
}

static const gchar *fu_floss_device_introspection_xml =
    "<node>"
    "  <interface name='org.chromium.bluetooth.BluetoothGattCallback'>"
    "    <method name='OnClientRegistered'>"
    "      <arg type='u' name='status' direction='in'/>"
    "      <arg type='i' name='client_id' direction='in'/>"
    "    </method>"
    "    <method name='OnClientConnectionState'>"
    "      <arg type='u' name='status' direction='in'/>"
    "      <arg type='i' name='client_id' direction='in'/>"
    "      <arg type='b' name='connected' direction='in'/>"
    "      <arg type='s' name='addr' direction='in'/>"
    "    </method>"
    "    <method name='OnSearchComplete'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "      <arg type='aa{sv}' name='services' direction='in'/>"
    "      <arg type='u' name='status' direction='in'/>"
    "    </method>"
    "    <method name='OnCharacteristicRead'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "      <arg type='u' name='status' direction='in'/>"
    "      <arg type='i' name='handle' direction='in'/>"
    "      <arg type='ay' name='value' direction='in'/>"
    "    </method>"
    "    <method name='OnCharacteristicWrite'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "      <arg type='u' name='status' direction='in'/>"
    "      <arg type='i' name='handle' direction='in'/>"
    "    </method>"
    "    <method name='OnNotify'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "      <arg type='i' name='handle' direction='in'/>"
    "      <arg type='ay' name='value' direction='in'/>"
    "    </method>"
    "    <method name='OnDescriptorRead'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "      <arg type='u' name='status' direction='in'/>"
    "      <arg type='i' name='handle' direction='in'/>"
    "      <arg type='ay' name='value' direction='in'/>"
    "    </method>"
    "    <method name='OnDescriptorWrite'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "      <arg type='u' name='status' direction='in'/>"
    "      <arg type='i' name='handle' direction='in'/>"
    "    </method>"
    "    <method name='OnServiceChanged'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "    </method>"
    "    <method name='OnConnectionUpdated'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "      <arg type='i' name='interval' direction='in'/>"
    "      <arg type='i' name='latency' direction='in'/>"
    "      <arg type='i' name='timeout' direction='in'/>"
    "      <arg type='u' name='status' direction='in'/>"
    "    </method>"
    "    <method name='OnPhyUpdate'>"
    "      <arg type='s' name='addr' direction='in'/>"
    "      <arg type='u' name='tx_phy' direction='in'/>"
    "      <arg type='u' name='rx_phy' direction='in'/>"
    "      <arg type='u' name='status' direction='in'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static const GDBusInterfaceVTable fu_floss_device_vtable = {
    .method_call = fu_floss_device_method_call,
};

static gboolean
fu_floss_device_register_object(FuFlossDevice *self, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	GDBusConnection *connection = g_dbus_proxy_get_connection(priv->proxy_gatt);
	g_autoptr(GDBusNodeInfo) node_info = NULL;

	if (priv->registration_id != 0)
		return TRUE;
	node_info = g_dbus_node_info_new_for_xml(fu_floss_device_introspection_xml, error);
	if (node_info == NULL)
		return FALSE;
	if (priv->callback_path == NULL) {
		g_autofree gchar *address_safe = g_strdup(priv->address);
		g_strdelimit(address_safe, ":", '_');
		priv->callback_path =
		    g_strdup_printf("/org/freedesktop/fwupd/floss/%s/gatt_callback", address_safe);
	}
	priv->registration_id = g_dbus_connection_register_object(connection,
								  priv->callback_path,
								  node_info->interfaces[0],
								  &fu_floss_device_vtable,
								  self,
								  NULL,
								  error);
	return priv->registration_id != 0;
}

static void
fu_floss_device_unregister_object(FuFlossDevice *self)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	if (priv->registration_id != 0 && priv->proxy_gatt != NULL) {
		g_dbus_connection_unregister_object(g_dbus_proxy_get_connection(priv->proxy_gatt),
						    priv->registration_id);
	}
	priv->registration_id = 0;
}

static gboolean
fu_floss_device_parse_services(FuFlossDevice *self, GVariant *services, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	for (gsize i = 0; i < g_variant_n_children(services); i++) {
		g_autoptr(GVariant) service = g_variant_get_child_value(services, i);
		g_autoptr(GVariant) chars = NULL;

		chars = g_variant_lookup_value(service, "characteristics", NULL);
		if (chars == NULL || !g_variant_is_of_type(chars, G_VARIANT_TYPE("aa{sv}")))
			continue;
		for (gsize j = 0; j < g_variant_n_children(chars); j++) {
			gint32 handle = 0;
			gint32 write_type = FU_FLOSS_DEVICE_GATT_WRITE_TYPE_WRITE;
			g_autofree gchar *uuid = NULL;
			g_autoptr(GVariant) characteristic = g_variant_get_child_value(chars, j);
			g_autoptr(GVariant) uuid_v = NULL;

			uuid_v = g_variant_lookup_value(characteristic, "uuid", NULL);
			if (uuid_v == NULL)
				continue;
			uuid = fu_floss_device_uuid_from_variant(uuid_v, error);
			if (uuid == NULL)
				return FALSE;
			if (!fu_floss_device_variant_lookup_int32(characteristic,
								  "instance_id",
								  &handle)) {
				g_set_error(error,
					    FWUPD_ERROR,
					    FWUPD_ERROR_INVALID_DATA,
					    "no instance_id for characteristic %s",
					    uuid);
				return FALSE;
			}
			if (!fu_floss_device_variant_lookup_int32(characteristic,
								  "write_type",
								  &write_type))
				write_type = FU_FLOSS_DEVICE_GATT_WRITE_TYPE_WRITE;
			fu_floss_device_add_uuid_handle(self, uuid, handle, (guint32)write_type);
		}
	}
	g_debug("discovered %u GATT characteristics for %s", priv->uuids->len, priv->address);
	return TRUE;
}

static void
fu_floss_device_teardown(FuFlossDevice *self)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	if (priv->client_id != 0 && priv->proxy_gatt != NULL) {
		g_autoptr(GError) error_disconnect = NULL;
		g_autoptr(GError) error_unregister = NULL;
		g_autoptr(GVariant) val1 = NULL;
		g_autoptr(GVariant) val2 = NULL;

		val1 = g_dbus_proxy_call_sync(priv->proxy_gatt,
					      "ClientDisconnect",
					      g_variant_new("(is)", priv->client_id, priv->address),
					      G_DBUS_CALL_FLAGS_NONE,
					      -1,
					      NULL,
					      &error_disconnect);
		if (val1 == NULL)
			g_debug("failed to call ClientDisconnect: %s", error_disconnect->message);
		val2 = g_dbus_proxy_call_sync(priv->proxy_gatt,
					      "UnregisterClient",
					      g_variant_new("(i)", priv->client_id),
					      G_DBUS_CALL_FLAGS_NONE,
					      -1,
					      NULL,
					      &error_unregister);
		if (val2 == NULL)
			g_debug("failed to call UnregisterClient: %s", error_unregister->message);
	}
	priv->client_id = 0;
	fu_floss_device_unregister_object(self);
	g_ptr_array_set_size(priv->uuids, 0);
}

static gboolean
fu_floss_device_open_internal(FuFlossDevice *self, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	/* export the GATT callback object */
	if (!fu_floss_device_register_object(self, error))
		return FALSE;

	/* register a GATT client */
	{
		g_autofree gchar *app_uuid = g_uuid_string_random();
		g_autoptr(FuFlossDeviceOp) op =
		    fu_floss_device_op_new(FU_FLOSS_DEVICE_OP_KIND_CLIENT_REGISTERED);
		g_autoptr(GVariant) val = NULL;

		priv->op = op;
		val = g_dbus_proxy_call_sync(
		    priv->proxy_gatt,
		    "RegisterClient",
		    g_variant_new("(sob)", app_uuid, priv->callback_path, FALSE),
		    G_DBUS_CALL_FLAGS_NONE,
		    -1,
		    NULL,
		    error);
		if (val == NULL) {
			priv->op = NULL;
			g_prefix_error_literal(error, "failed to call RegisterClient: ");
			return FALSE;
		}
		if (!fu_floss_device_op_wait(self, op, error)) {
			g_prefix_error_literal(error, "failed to register GATT client: ");
			return FALSE;
		}
		priv->client_id = op->client_id;
	}

	/* connect the GATT client to the device */
	{
		g_autoptr(FuFlossDeviceOp) op =
		    fu_floss_device_op_new(FU_FLOSS_DEVICE_OP_KIND_CONNECTION_STATE);
		g_autoptr(GVariant) val = NULL;

		priv->op = op;
		val = g_dbus_proxy_call_sync(priv->proxy_gatt,
					     "ClientConnect",
					     g_variant_new("(isbubu)",
							   priv->client_id,
							   priv->address,
							   TRUE, /* is_direct */
							   FU_FLOSS_DEVICE_BT_TRANSPORT_AUTO,
							   FALSE, /* opportunistic */
							   FU_FLOSS_DEVICE_LE_PHY_1M),
					     G_DBUS_CALL_FLAGS_NONE,
					     -1,
					     NULL,
					     error);
		if (val == NULL) {
			priv->op = NULL;
			g_prefix_error_literal(error, "failed to call ClientConnect: ");
			return FALSE;
		}
		if (!fu_floss_device_op_wait(self, op, error)) {
			g_prefix_error_literal(error, "failed to connect GATT client: ");
			return FALSE;
		}
		if (!op->connected) {
			g_set_error_literal(error,
					    FWUPD_ERROR,
					    FWUPD_ERROR_NOT_SUPPORTED,
					    "GATT client was not connected");
			return FALSE;
		}
	}

	/* discover services and build the UUID to handle map */
	{
		g_autoptr(FuFlossDeviceOp) op =
		    fu_floss_device_op_new(FU_FLOSS_DEVICE_OP_KIND_SEARCH_COMPLETE);
		g_autoptr(GVariant) val = NULL;

		priv->op = op;
		val = g_dbus_proxy_call_sync(priv->proxy_gatt,
					     "DiscoverServices",
					     g_variant_new("(is)", priv->client_id, priv->address),
					     G_DBUS_CALL_FLAGS_NONE,
					     -1,
					     NULL,
					     error);
		if (val == NULL) {
			priv->op = NULL;
			g_prefix_error_literal(error, "failed to call DiscoverServices: ");
			return FALSE;
		}
		if (!fu_floss_device_op_wait(self, op, error)) {
			g_prefix_error_literal(error, "failed to discover services: ");
			return FALSE;
		}
		if (op->services == NULL) {
			g_set_error_literal(error,
					    FWUPD_ERROR,
					    FWUPD_ERROR_INVALID_DATA,
					    "no services returned");
			return FALSE;
		}
		if (!fu_floss_device_parse_services(self, op->services, error))
			return FALSE;
	}

	/* success */
	return TRUE;
}

static gboolean
fu_floss_device_open(FuDevice *device, GError **error)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(device);
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	/* emulated */
	if (fu_device_has_flag(device, FWUPD_DEVICE_FLAG_EMULATED))
		return TRUE;

	/* sanity check */
	if (priv->proxy_gatt == NULL) {
		g_set_error_literal(error,
				    FWUPD_ERROR,
				    FWUPD_ERROR_NOT_SUPPORTED,
				    "no GATT proxy set");
		return FALSE;
	}
	if (!fu_floss_device_open_internal(self, error)) {
		fu_floss_device_teardown(self);
		return FALSE;
	}
	return TRUE;
}

static gboolean
fu_floss_device_close(FuDevice *device, GError **error)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(device);

	/* emulated */
	if (fu_device_has_flag(device, FWUPD_DEVICE_FLAG_EMULATED))
		return TRUE;

	fu_floss_device_teardown(self);
	return TRUE;
}

/**
 * fu_floss_device_get_address:
 * @self: a #FuFlossDevice
 *
 * Gets the Bluetooth device address, e.g. `AA:BB:CC:DD:EE:FF`.
 *
 * Returns: (nullable): the address, or %NULL if unset
 *
 * Since: 2.1.4
 **/
const gchar *
fu_floss_device_get_address(FuFlossDevice *self)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	g_return_val_if_fail(FU_IS_FLOSS_DEVICE(self), NULL);
	return priv->address;
}

static void
fu_floss_device_set_address(FuFlossDevice *self, const gchar *address)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	if (g_strcmp0(priv->address, address) == 0)
		return;
	g_free(priv->address);
	priv->address = g_strdup(address);
}

/**
 * fu_floss_device_read:
 * @self: a #FuFlossDevice
 * @uuid: the UUID, e.g. `00cde35c-7062-11eb-9439-0242ac130002`
 * @error: (nullable): optional return location for an error
 *
 * Reads from a GATT characteristic on the device.
 *
 * The device has to be open, as the UUID to handle mapping is only built
 * when the GATT services have been discovered.
 *
 * Returns: (transfer full): data, or %NULL for error
 *
 * Since: 2.1.4
 **/
GByteArray *
fu_floss_device_read(FuFlossDevice *self, const gchar *uuid, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	FuFlossDeviceUuidItem *item;
	FuDeviceEvent *event = NULL;
	g_autofree gchar *event_id = NULL;
	g_autofree gchar *title = NULL;
	g_autoptr(FuFlossDeviceOp) op = NULL;
	g_autoptr(GVariant) val = NULL;

	g_return_val_if_fail(FU_IS_FLOSS_DEVICE(self), NULL);
	g_return_val_if_fail(uuid != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	/* need event ID */
	if (fu_device_has_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_EMULATED) ||
	    fu_context_has_flag(fu_device_get_context(FU_DEVICE(self)),
				FU_CONTEXT_FLAG_SAVE_EVENTS)) {
		event_id = g_strdup_printf("Read:Uuid=%s", uuid);
	}

	/* emulated */
	if (fu_device_has_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_EMULATED)) {
		event = fu_device_load_event(FU_DEVICE(self), event_id, error);
		if (event == NULL)
			return NULL;
		if (!fu_device_event_check_error(event, error))
			return NULL;
		return fu_device_event_get_byte_array(event, "Data", error);
	}

	/* save */
	if (event_id != NULL)
		event = fu_device_save_event(FU_DEVICE(self), event_id);

	/* sanity check */
	if (priv->client_id == 0) {
		g_set_error_literal(error,
				    FWUPD_ERROR,
				    FWUPD_ERROR_NOT_SUPPORTED,
				    "device has not been opened");
		return NULL;
	}
	item = fu_floss_device_get_uuid_item(self, uuid, error);
	if (item == NULL)
		return NULL;

	op = fu_floss_device_op_new(FU_FLOSS_DEVICE_OP_KIND_CHARACTERISTIC_READ);
	op->handle = item->handle;
	priv->op = op;
	val = g_dbus_proxy_call_sync(priv->proxy_gatt,
				     "ReadCharacteristic",
				     g_variant_new("(isii)",
						   priv->client_id,
						   priv->address,
						   item->handle,
						   FU_FLOSS_DEVICE_AUTH_REQ_NONE),
				     G_DBUS_CALL_FLAGS_NONE,
				     -1,
				     NULL,
				     error);
	if (val == NULL) {
		priv->op = NULL;
		g_prefix_error_literal(error, "failed to call ReadCharacteristic: ");
		return NULL;
	}
	if (!fu_floss_device_op_wait(self, op, error)) {
		g_prefix_error(error, "failed to read %s: ", uuid);
		return NULL;
	}
	if (op->value == NULL) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "no data returned for %s",
			    uuid);
		return NULL;
	}

	/* debug a bit */
	title = g_strdup_printf("ReadCharacteristic[%s]", uuid);
	fu_dump_raw(G_LOG_DOMAIN, title, op->value->data, op->value->len);

	/* save response */
	if (event != NULL)
		fu_device_event_set_byte_array(event, "Data", op->value);

	/* success */
	return g_steal_pointer(&op->value);
}

/**
 * fu_floss_device_read_string:
 * @self: a #FuFlossDevice
 * @uuid: the UUID, e.g. `00cde35c-7062-11eb-9439-0242ac130002`
 * @error: (nullable): optional return location for an error
 *
 * Reads a string from a GATT characteristic on the device.
 *
 * Returns: (transfer full): NUL-terminated string, or %NULL for error
 *
 * Since: 2.1.4
 **/
gchar *
fu_floss_device_read_string(FuFlossDevice *self, const gchar *uuid, GError **error)
{
	g_autoptr(GByteArray) buf = fu_floss_device_read(self, uuid, error);
	if (buf == NULL)
		return NULL;
	if (!g_utf8_validate((const gchar *)buf->data, buf->len, NULL)) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "UUID %s did not return a valid UTF-8 string",
			    uuid);
		return NULL;
	}
	return g_strndup((const gchar *)buf->data, buf->len);
}

/**
 * fu_floss_device_write:
 * @self: a #FuFlossDevice
 * @uuid: the UUID, e.g. `00cde35c-7062-11eb-9439-0242ac130002`
 * @buf: data array
 * @error: (nullable): optional return location for an error
 *
 * Writes to a GATT characteristic on the device, using the write type
 * discovered for the characteristic.
 *
 * Returns: %TRUE if all the data was written
 *
 * Since: 2.1.4
 **/
gboolean
fu_floss_device_write(FuFlossDevice *self, const gchar *uuid, GByteArray *buf, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	FuFlossDeviceUuidItem *item;
	FuDeviceEvent *event = NULL;
	g_autofree gchar *event_id = NULL;
	g_autofree gchar *title = NULL;
	g_autoptr(FuFlossDeviceOp) op = NULL;
	g_autoptr(GVariant) val = NULL;

	g_return_val_if_fail(FU_IS_FLOSS_DEVICE(self), FALSE);
	g_return_val_if_fail(uuid != NULL, FALSE);
	g_return_val_if_fail(buf != NULL, FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	/* need event ID */
	if (fu_device_has_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_EMULATED) ||
	    fu_context_has_flag(fu_device_get_context(FU_DEVICE(self)),
				FU_CONTEXT_FLAG_SAVE_EVENTS)) {
		g_autofree gchar *data_base64 = g_base64_encode(buf->data, buf->len);
		event_id = g_strdup_printf("Write:Uuid=%s,Data=%s,Length=0x%x",
					   uuid,
					   data_base64,
					   (guint)buf->len);
	}

	/* emulated */
	if (fu_device_has_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_EMULATED)) {
		event = fu_device_load_event(FU_DEVICE(self), event_id, error);
		if (event == NULL)
			return FALSE;
		return fu_device_event_check_error(event, error);
	}

	/* save */
	if (event_id != NULL)
		event = fu_device_save_event(FU_DEVICE(self), event_id);

	/* sanity check */
	if (priv->client_id == 0) {
		g_set_error_literal(error,
				    FWUPD_ERROR,
				    FWUPD_ERROR_NOT_SUPPORTED,
				    "device has not been opened");
		return FALSE;
	}
	item = fu_floss_device_get_uuid_item(self, uuid, error);
	if (item == NULL)
		return FALSE;

	/* debug a bit */
	title = g_strdup_printf("WriteCharacteristic[%s]", uuid);
	fu_dump_raw(G_LOG_DOMAIN, title, buf->data, buf->len);

	op = fu_floss_device_op_new(FU_FLOSS_DEVICE_OP_KIND_CHARACTERISTIC_WRITE);
	op->handle = item->handle;
	priv->op = op;
	val = g_dbus_proxy_call_sync(priv->proxy_gatt,
				     "WriteCharacteristic",
				     g_variant_new("(isiui@ay)",
						   priv->client_id,
						   priv->address,
						   item->handle,
						   item->write_type,
						   FU_FLOSS_DEVICE_AUTH_REQ_NONE,
						   g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE,
									     buf->data,
									     buf->len,
									     sizeof(guint8))),
				     G_DBUS_CALL_FLAGS_NONE,
				     -1,
				     NULL,
				     error);
	if (val == NULL) {
		priv->op = NULL;
		g_prefix_error_literal(error, "failed to call WriteCharacteristic: ");
		return FALSE;
	}
	if (g_variant_is_of_type(val, G_VARIANT_TYPE("(u)"))) {
		guint32 request_status = 0;
		g_variant_get(val, "(u)", &request_status);
		if (request_status != FU_FLOSS_DEVICE_WRITE_REQUEST_STATUS_OK) {
			priv->op = NULL;
			g_set_error(error,
				    FWUPD_ERROR,
				    FWUPD_ERROR_WRITE,
				    "write request was not accepted: 0x%x",
				    (guint)request_status);
			return FALSE;
		}
	}
	if (!fu_floss_device_op_wait(self, op, error)) {
		g_prefix_error(error, "failed to write %s: ", uuid);
		return FALSE;
	}

	/* success */
	return TRUE;
}

static gboolean
fu_floss_device_notify(FuFlossDevice *self, const gchar *uuid, gboolean enable, GError **error)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	FuFlossDeviceUuidItem *item;
	g_autoptr(GVariant) val = NULL;

	/* emulated */
	if (fu_device_has_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_EMULATED))
		return TRUE;

	/* sanity check */
	if (priv->client_id == 0) {
		g_set_error_literal(error,
				    FWUPD_ERROR,
				    FWUPD_ERROR_NOT_SUPPORTED,
				    "device has not been opened");
		return FALSE;
	}
	item = fu_floss_device_get_uuid_item(self, uuid, error);
	if (item == NULL)
		return FALSE;
	val = g_dbus_proxy_call_sync(
	    priv->proxy_gatt,
	    "RegisterForNotification",
	    g_variant_new("(isib)", priv->client_id, priv->address, item->handle, enable),
	    G_DBUS_CALL_FLAGS_NONE,
	    -1,
	    NULL,
	    error);
	if (val == NULL) {
		g_prefix_error_literal(error, "failed to call RegisterForNotification: ");
		return FALSE;
	}
	return TRUE;
}

/**
 * fu_floss_device_notify_start:
 * @self: a #FuFlossDevice
 * @uuid: the UUID, e.g. `00cde35c-7062-11eb-9439-0242ac130002`
 * @error: (nullable): optional return location for an error
 *
 * Enables notifications for a GATT characteristic. The data of each
 * notification is emitted using the [signal@FuFlossDevice::changed] signal.
 *
 * Returns: %TRUE if the method call completed successfully.
 *
 * Since: 2.1.4
 **/
gboolean
fu_floss_device_notify_start(FuFlossDevice *self, const gchar *uuid, GError **error)
{
	g_return_val_if_fail(FU_IS_FLOSS_DEVICE(self), FALSE);
	g_return_val_if_fail(uuid != NULL, FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);
	return fu_floss_device_notify(self, uuid, TRUE, error);
}

/**
 * fu_floss_device_notify_stop:
 * @self: a #FuFlossDevice
 * @uuid: the UUID, e.g. `00cde35c-7062-11eb-9439-0242ac130002`
 * @error: (nullable): optional return location for an error
 *
 * Disables notifications for a GATT characteristic.
 *
 * Returns: %TRUE if the method call completed successfully.
 *
 * Since: 2.1.4
 **/
gboolean
fu_floss_device_notify_stop(FuFlossDevice *self, const gchar *uuid, GError **error)
{
	g_return_val_if_fail(FU_IS_FLOSS_DEVICE(self), FALSE);
	g_return_val_if_fail(uuid != NULL, FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);
	return fu_floss_device_notify(self, uuid, FALSE, error);
}

static void
fu_floss_device_to_string(FuDevice *device, guint idt, GString *str)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(device);
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	fwupd_codec_string_append(str, idt, "Address", priv->address);
	for (guint i = 0; i < priv->uuids->len; i++) {
		FuFlossDeviceUuidItem *item = g_ptr_array_index(priv->uuids, i);
		g_autofree gchar *value = g_strdup_printf("0x%x", (guint)item->handle);
		fwupd_codec_string_append(str, idt + 1, item->uuid, value);
	}
}

static void
fu_floss_device_incorporate(FuDevice *device, FuDevice *donor)
{
	FuFlossDevice *uself = FU_FLOSS_DEVICE(device);
	FuFlossDevice *udonor = FU_FLOSS_DEVICE(donor);
	FuFlossDevicePrivate *priv = GET_PRIVATE(uself);
	FuFlossDevicePrivate *privdonor = GET_PRIVATE(udonor);

	g_return_if_fail(FU_IS_FLOSS_DEVICE(device));
	g_return_if_fail(FU_IS_FLOSS_DEVICE(donor));

	for (guint i = 0; i < privdonor->uuids->len; i++) {
		FuFlossDeviceUuidItem *item = g_ptr_array_index(privdonor->uuids, i);
		fu_floss_device_add_uuid_handle(uself, item->uuid, item->handle, item->write_type);
	}
	if (priv->address == NULL && privdonor->address != NULL)
		fu_floss_device_set_address(uself, privdonor->address);
	if (priv->proxy == NULL && privdonor->proxy != NULL)
		priv->proxy = g_object_ref(privdonor->proxy);
	if (priv->proxy_gatt == NULL && privdonor->proxy_gatt != NULL)
		priv->proxy_gatt = g_object_ref(privdonor->proxy_gatt);
}

static gchar *
fu_floss_device_convert_version(FuDevice *device, guint64 version_raw)
{
	return fu_version_from_uint16(version_raw, fu_device_get_version_format(device));
}

static void
fu_floss_device_add_json(FuDevice *device, FwupdJsonObject *json_obj, FwupdCodecFlags flags)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(device);
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	/* optional properties */
	fwupd_json_object_add_string(json_obj, "GType", "FuFlossDevice");
	fwupd_json_object_add_string(json_obj, "PhysicalId", fu_device_get_physical_id(device));
	fwupd_json_object_add_string(json_obj, "LogicalId", fu_device_get_logical_id(device));
	fwupd_json_object_add_string(json_obj, "BackendId", fu_device_get_backend_id(device));
	fwupd_json_object_add_string(json_obj, "Name", fu_device_get_name(device));
	fwupd_json_object_add_string(json_obj, "Address", priv->address);

	/* UUID -> handle */
	if (priv->uuids->len > 0) {
		g_autoptr(FwupdJsonArray) json_arr = fwupd_json_array_new();
		for (guint i = 0; i < priv->uuids->len; i++) {
			FuFlossDeviceUuidItem *item = g_ptr_array_index(priv->uuids, i);
			g_autoptr(FwupdJsonObject) json_obj_tmp = fwupd_json_object_new();
			fwupd_json_object_add_string(json_obj_tmp, "Uuid", item->uuid);
			fwupd_json_object_add_integer(json_obj_tmp, "Handle", item->handle);
			fwupd_json_object_add_integer(json_obj_tmp, "WriteType", item->write_type);
			fwupd_json_array_add_object(json_arr, json_obj_tmp);
		}
		fwupd_json_object_add_array(json_obj, "Uuids", json_arr);
	}
}

static gboolean
fu_floss_device_from_json(FuDevice *device, FwupdJsonObject *json_obj, GError **error)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(device);
	const gchar *tmp;
	g_autoptr(FwupdJsonArray) json_array_uuids = NULL;

	tmp = fwupd_json_object_get_string(json_obj, "PhysicalId", NULL);
	if (tmp != NULL)
		fu_device_set_physical_id(device, tmp);
	tmp = fwupd_json_object_get_string(json_obj, "LogicalId", NULL);
	if (tmp != NULL)
		fu_device_set_logical_id(device, tmp);
	tmp = fwupd_json_object_get_string(json_obj, "BackendId", NULL);
	if (tmp != NULL)
		fu_device_set_backend_id(device, tmp);
	tmp = fwupd_json_object_get_string(json_obj, "Name", NULL);
	if (tmp != NULL)
		fu_device_set_name(device, tmp);
	tmp = fwupd_json_object_get_string(json_obj, "Address", NULL);
	if (tmp != NULL)
		fu_floss_device_set_address(self, tmp);

	/* array of UUIDs -> handles */
	json_array_uuids = fwupd_json_object_get_array(json_obj, "Uuids", NULL);
	if (json_array_uuids != NULL) {
		for (guint i = 0; i < fwupd_json_array_get_size(json_array_uuids); i++) {
			const gchar *uuid;
			gint64 handle = 0;
			gint64 write_type = FU_FLOSS_DEVICE_GATT_WRITE_TYPE_WRITE;
			g_autoptr(FwupdJsonObject) json_obj_tmp = NULL;

			json_obj_tmp = fwupd_json_array_get_object(json_array_uuids, i, error);
			if (json_obj_tmp == NULL)
				return FALSE;
			uuid = fwupd_json_object_get_string(json_obj_tmp, "Uuid", error);
			if (uuid == NULL)
				return FALSE;
			if (!fwupd_json_object_get_integer_with_default(json_obj_tmp,
									"Handle",
									&handle,
									0,
									error))
				return FALSE;
			if (!fwupd_json_object_get_integer_with_default(
				json_obj_tmp,
				"WriteType",
				&write_type,
				FU_FLOSS_DEVICE_GATT_WRITE_TYPE_WRITE,
				error))
				return FALSE;
			fu_floss_device_add_uuid_handle(self,
							uuid,
							(gint32)handle,
							(guint32)write_type);
		}
	}

	/* success */
	return TRUE;
}

static void
fu_floss_device_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(object);
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	switch (prop_id) {
	case PROP_PROXY:
		g_value_set_object(value, priv->proxy);
		break;
	case PROP_PROXY_GATT:
		g_value_set_object(value, priv->proxy_gatt);
		break;
	case PROP_ADDRESS:
		g_value_set_string(value, priv->address);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
fu_floss_device_set_property(GObject *object, guint prop_id, const GValue *value, GParamSpec *pspec)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(object);
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	switch (prop_id) {
	case PROP_PROXY:
		priv->proxy = g_value_dup_object(value);
		break;
	case PROP_PROXY_GATT:
		priv->proxy_gatt = g_value_dup_object(value);
		break;
	case PROP_ADDRESS:
		fu_floss_device_set_address(self, g_value_get_string(value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
fu_floss_device_finalize(GObject *object)
{
	FuFlossDevice *self = FU_FLOSS_DEVICE(object);
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);

	fu_floss_device_unregister_object(self);
	g_free(priv->address);
	g_free(priv->callback_path);
	g_ptr_array_unref(priv->uuids);
	if (priv->proxy != NULL)
		g_object_unref(priv->proxy);
	if (priv->proxy_gatt != NULL)
		g_object_unref(priv->proxy_gatt);
	G_OBJECT_CLASS(fu_floss_device_parent_class)->finalize(object);
}

static void
fu_floss_device_init(FuFlossDevice *self)
{
	FuFlossDevicePrivate *priv = GET_PRIVATE(self);
	priv->uuids =
	    g_ptr_array_new_with_free_func((GDestroyNotify)fu_floss_device_uuid_item_free);
	fu_device_add_flag(FU_DEVICE(self), FWUPD_DEVICE_FLAG_CAN_EMULATION_TAG);
}

static void
fu_floss_device_class_init(FuFlossDeviceClass *klass)
{
	FuDeviceClass *device_class = FU_DEVICE_CLASS(klass);
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GParamSpec *pspec;

	object_class->get_property = fu_floss_device_get_property;
	object_class->set_property = fu_floss_device_set_property;
	object_class->finalize = fu_floss_device_finalize;
	device_class->probe = fu_floss_device_probe;
	device_class->open = fu_floss_device_open;
	device_class->close = fu_floss_device_close;
	device_class->to_string = fu_floss_device_to_string;
	device_class->incorporate = fu_floss_device_incorporate;
	device_class->convert_version = fu_floss_device_convert_version;
	device_class->from_json = fu_floss_device_from_json;
	device_class->add_json = fu_floss_device_add_json;

	/**
	 * FuFlossDevice::changed:
	 * @self: the #FuFlossDevice instance that emitted the signal
	 * @uuid: the UUID that changed
	 * @value: the notified data as a #GBytes
	 *
	 * The ::changed signal is emitted when a notification has been received
	 * for a characteristic with a specific UUID.
	 *
	 * Since: 2.1.4
	 **/
	signals[SIGNAL_CHANGED] = g_signal_new("changed",
					       G_TYPE_FROM_CLASS(object_class),
					       G_SIGNAL_RUN_LAST,
					       0,
					       NULL,
					       NULL,
					       NULL,
					       G_TYPE_NONE,
					       2,
					       G_TYPE_STRING,
					       G_TYPE_BYTES);

	/**
	 * FuFlossDevice:proxy:
	 *
	 * The D-Bus proxy for the org.chromium.bluetooth.Bluetooth adapter interface.
	 *
	 * Since: 2.1.4
	 */
	pspec = g_param_spec_object("proxy",
				    NULL,
				    NULL,
				    G_TYPE_DBUS_PROXY,
				    G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_NAME);
	g_object_class_install_property(object_class, PROP_PROXY, pspec);

	/**
	 * FuFlossDevice:proxy-gatt:
	 *
	 * The D-Bus proxy for the org.chromium.bluetooth.BluetoothGatt interface.
	 *
	 * Since: 2.1.4
	 */
	pspec = g_param_spec_object("proxy-gatt",
				    NULL,
				    NULL,
				    G_TYPE_DBUS_PROXY,
				    G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_NAME);
	g_object_class_install_property(object_class, PROP_PROXY_GATT, pspec);

	/**
	 * FuFlossDevice:address:
	 *
	 * The Bluetooth device address, e.g. `AA:BB:CC:DD:EE:FF`.
	 *
	 * Since: 2.1.4
	 */
	pspec = g_param_spec_string("address",
				    NULL,
				    NULL,
				    NULL,
				    G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_NAME);
	g_object_class_install_property(object_class, PROP_ADDRESS, pspec);
}
