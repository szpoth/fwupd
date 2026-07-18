/*
 * Copyright 2026 Saketh Reddy <reddy.saketh@gmail.com>
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#define G_LOG_DOMAIN "FuBackend"

#include "config.h"

#include "fu-floss-backend.h"
#include "fu-floss-device.h"

struct _FuFlossBackend {
	FuBackend parent_instance;
	GDBusProxy *proxy_manager; /* org.chromium.bluetooth.Manager */
	GDBusProxy *proxy_adapter; /* org.chromium.bluetooth.Bluetooth */
	GDBusProxy *proxy_gatt;	   /* org.chromium.bluetooth.BluetoothGatt */
	gint32 hci;
	gboolean use_hotplug;
	guint registration_manager_id;
	guint registration_adapter_id;
	guint registration_conn_id;
};

G_DEFINE_TYPE(FuFlossBackend, fu_floss_backend, FU_TYPE_BACKEND)

#define FU_FLOSS_BACKEND_TIMEOUT       1500 /* ms */
#define FU_FLOSS_BACKEND_PROXY_TIMEOUT 5000 /* ms */

#define FU_FLOSS_BACKEND_BT_BOND_STATE_BONDED 2

static gboolean
fu_floss_backend_ensure_adapter(FuFlossBackend *self, GError **error);
static void
fu_floss_backend_teardown_adapter(FuFlossBackend *self);
static gboolean
fu_floss_backend_enumerate_devices(FuFlossBackend *self, GError **error);

/* be forgiving about the exact integer type to survive ABI drift */
static gboolean
fu_floss_backend_variant_to_int32(GVariant *value, gint32 *out)
{
	if (g_variant_is_of_type(value, G_VARIANT_TYPE_INT32)) {
		*out = g_variant_get_int32(value);
		return TRUE;
	}
	if (g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32)) {
		*out = (gint32)g_variant_get_uint32(value);
		return TRUE;
	}
	return FALSE;
}

static gboolean
fu_floss_backend_variant_get_child_int32(GVariant *parameters, gsize idx, gint32 *out)
{
	g_autoptr(GVariant) child = NULL;

	if (idx >= g_variant_n_children(parameters))
		return FALSE;
	child = g_variant_get_child_value(parameters, idx);
	return fu_floss_backend_variant_to_int32(child, out);
}

static gboolean
fu_floss_backend_variant_get_child_boolean(GVariant *parameters, gsize idx, gboolean *out)
{
	g_autoptr(GVariant) child = NULL;

	if (idx >= g_variant_n_children(parameters))
		return FALSE;
	child = g_variant_get_child_value(parameters, idx);
	if (!g_variant_is_of_type(child, G_VARIANT_TYPE_BOOLEAN))
		return FALSE;
	*out = g_variant_get_boolean(child);
	return TRUE;
}

/* the BluetoothDevice struct is marshaled as {'address': <'…'>, 'name': <'…'>} */
static gchar *
fu_floss_backend_remote_device_get_address(GVariant *dict)
{
	g_autoptr(GVariant) value = g_variant_lookup_value(dict, "address", G_VARIANT_TYPE_STRING);
	if (value == NULL)
		return NULL;
	return g_variant_dup_string(value, NULL);
}

static gchar *
fu_floss_backend_remote_device_get_name(GVariant *dict)
{
	g_autoptr(GVariant) value = g_variant_lookup_value(dict, "name", G_VARIANT_TYPE_STRING);
	if (value == NULL)
		return NULL;
	return g_variant_dup_string(value, NULL);
}

static GVariant *
fu_floss_backend_build_remote_device_arg(const gchar *address, const gchar *name)
{
	GVariantBuilder builder;

	g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&builder, "{sv}", "address", g_variant_new_string(address));
	g_variant_builder_add(&builder,
			      "{sv}",
			      "name",
			      g_variant_new_string(name != NULL ? name : ""));
	return g_variant_new("(a{sv})", &builder);
}

static gboolean
fu_floss_backend_get_connection_state(FuFlossBackend *self,
				      const gchar *address,
				      const gchar *name,
				      gint32 *state,
				      GError **error)
{
	g_autoptr(GVariant) val = NULL;

	val = g_dbus_proxy_call_sync(self->proxy_adapter,
				     "GetConnectionState",
				     fu_floss_backend_build_remote_device_arg(address, name),
				     G_DBUS_CALL_FLAGS_NONE,
				     -1,
				     NULL,
				     error);
	if (val == NULL) {
		g_prefix_error_literal(error, "failed to call GetConnectionState: ");
		return FALSE;
	}
	if (!fu_floss_backend_variant_get_child_int32(val, 0, state)) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "GetConnectionState returned %s, expected (u)",
			    g_variant_get_type_string(val));
		return FALSE;
	}
	return TRUE;
}

static gboolean
fu_floss_backend_get_bond_state(FuFlossBackend *self,
				const gchar *address,
				const gchar *name,
				gint32 *state,
				GError **error)
{
	g_autoptr(GVariant) val = NULL;

	val = g_dbus_proxy_call_sync(self->proxy_adapter,
				     "GetBondState",
				     fu_floss_backend_build_remote_device_arg(address, name),
				     G_DBUS_CALL_FLAGS_NONE,
				     -1,
				     NULL,
				     error);
	if (val == NULL) {
		g_prefix_error_literal(error, "failed to call GetBondState: ");
		return FALSE;
	}
	if (!fu_floss_backend_variant_get_child_int32(val, 0, state)) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "GetBondState returned %s, expected (u)",
			    g_variant_get_type_string(val));
		return FALSE;
	}
	return TRUE;
}

static void
fu_floss_backend_add_device(FuFlossBackend *self, const gchar *address)
{
	g_autoptr(FuFlossDevice) dev = NULL;

	/* is this an existing device we've previously added */
	if (fu_backend_lookup_by_id(FU_BACKEND(self), address) != NULL) {
		g_debug("ignoring existing Floss device: %s", address);
		return;
	}

	dev = g_object_new(FU_TYPE_FLOSS_DEVICE,
			   "backend-id",
			   address,
			   "address",
			   address,
			   "proxy",
			   self->proxy_adapter,
			   "proxy-gatt",
			   self->proxy_gatt,
			   NULL);
	g_info("adding suitable Floss device: %s", address);
	fu_backend_device_added(FU_BACKEND(self), FU_DEVICE(dev));
}

static void
fu_floss_backend_remove_device(FuFlossBackend *self, const gchar *address)
{
	FuDevice *device_tmp = fu_backend_lookup_by_id(FU_BACKEND(self), address);
	if (device_tmp == NULL)
		return;
	g_info("removing Floss device: %s", address);
	fu_backend_device_removed(FU_BACKEND(self), device_tmp);
}

/* a device is suitable when it is both bonded and connected */
static void
fu_floss_backend_maybe_add_device(FuFlossBackend *self, const gchar *address, const gchar *name)
{
	gint32 bond_state = 0;
	gint32 connection_state = 0;
	g_autoptr(GError) error_bond = NULL;
	g_autoptr(GError) error_conn = NULL;

	if (!fu_floss_backend_get_bond_state(self, address, name, &bond_state, &error_bond)) {
		g_warning("failed to get bond state for %s: %s", address, error_bond->message);
		return;
	}
	if (bond_state != FU_FLOSS_BACKEND_BT_BOND_STATE_BONDED) {
		g_debug("%s not bonded, ignoring", address);
		return;
	}
	if (!fu_floss_backend_get_connection_state(self,
						   address,
						   name,
						   &connection_state,
						   &error_conn)) {
		g_warning("failed to get connection state for %s: %s",
			  address,
			  error_conn->message);
		return;
	}
	if (connection_state == 0) {
		g_debug("%s not connected, ignoring", address);
		return;
	}
	fu_floss_backend_add_device(self, address);
}

/* incoming method calls from the Floss manager daemon */
static void
fu_floss_backend_manager_method_call(GDBusConnection *connection,
				     const gchar *sender,
				     const gchar *object_path,
				     const gchar *interface_name,
				     const gchar *method_name,
				     GVariant *parameters,
				     GDBusMethodInvocation *invocation,
				     gpointer user_data)
{
	FuFlossBackend *self = FU_FLOSS_BACKEND(user_data);

	if (g_strcmp0(method_name, "OnHciEnabledChanged") == 0) {
		gint32 hci = 0;
		gboolean enabled = FALSE;
		if (fu_floss_backend_variant_get_child_int32(parameters, 0, &hci) &&
		    fu_floss_backend_variant_get_child_boolean(parameters, 1, &enabled) &&
		    hci == self->hci) {
			g_debug("adapter hci%i enabled=%i", (gint)hci, enabled);
			if (enabled) {
				g_autoptr(GError) error_local = NULL;
				if (!fu_floss_backend_ensure_adapter(self, &error_local) ||
				    !fu_floss_backend_enumerate_devices(self, &error_local)) {
					g_warning("failed to use adapter hci%i: %s",
						  (gint)hci,
						  error_local->message);
				}
			} else {
				fu_floss_backend_teardown_adapter(self);
			}
		}
	} else if (g_strcmp0(method_name, "OnDefaultAdapterChanged") == 0) {
		gint32 hci = 0;
		if (fu_floss_backend_variant_get_child_int32(parameters, 0, &hci) &&
		    hci != self->hci) {
			g_autoptr(GError) error_local = NULL;
			g_debug("default adapter changed to hci%i", (gint)hci);
			fu_floss_backend_teardown_adapter(self);
			self->hci = hci;
			if (!fu_floss_backend_ensure_adapter(self, &error_local) ||
			    !fu_floss_backend_enumerate_devices(self, &error_local)) {
				g_warning("failed to use adapter hci%i: %s",
					  (gint)hci,
					  error_local->message);
			}
		}
	} else {
		g_debug("ignoring %s", method_name);
	}

	/* all callback methods are void */
	g_dbus_method_invocation_return_value(invocation, NULL);
}

/* incoming method calls from the Floss adapter daemon */
static void
fu_floss_backend_adapter_method_call(GDBusConnection *connection,
				     const gchar *sender,
				     const gchar *object_path,
				     const gchar *interface_name,
				     const gchar *method_name,
				     GVariant *parameters,
				     GDBusMethodInvocation *invocation,
				     gpointer user_data)
{
	FuFlossBackend *self = FU_FLOSS_BACKEND(user_data);

	if (g_strcmp0(method_name, "OnBondStateChanged") == 0) {
		gint32 state = 0;
		g_autoptr(GVariant) child = NULL;

		child = g_variant_get_child_value(parameters, 1);
		if (g_variant_is_of_type(child, G_VARIANT_TYPE_STRING) &&
		    fu_floss_backend_variant_get_child_int32(parameters, 2, &state)) {
			const gchar *address = g_variant_get_string(child, NULL);
			if (state == FU_FLOSS_BACKEND_BT_BOND_STATE_BONDED) {
				fu_floss_backend_maybe_add_device(self, address, NULL);
			} else {
				fu_floss_backend_remove_device(self, address);
			}
		}
	} else if (g_strcmp0(method_name, "OnDeviceConnected") == 0) {
		g_autoptr(GVariant) dict = g_variant_get_child_value(parameters, 0);
		g_autofree gchar *address = fu_floss_backend_remote_device_get_address(dict);
		g_autofree gchar *name = fu_floss_backend_remote_device_get_name(dict);
		if (address != NULL)
			fu_floss_backend_maybe_add_device(self, address, name);
	} else if (g_strcmp0(method_name, "OnDeviceDisconnected") == 0) {
		g_autoptr(GVariant) dict = g_variant_get_child_value(parameters, 0);
		g_autofree gchar *address = fu_floss_backend_remote_device_get_address(dict);
		if (address != NULL)
			fu_floss_backend_remove_device(self, address);
	} else {
		g_debug("ignoring %s", method_name);
	}

	/* all callback methods are void */
	g_dbus_method_invocation_return_value(invocation, NULL);
}

static const gchar *fu_floss_backend_manager_introspection_xml =
    "<node>"
    "  <interface name='org.chromium.bluetooth.ManagerCallback'>"
    "    <method name='OnHciDeviceChanged'>"
    "      <arg type='i' name='hci' direction='in'/>"
    "      <arg type='b' name='present' direction='in'/>"
    "    </method>"
    "    <method name='OnHciEnabledChanged'>"
    "      <arg type='i' name='hci' direction='in'/>"
    "      <arg type='b' name='enabled' direction='in'/>"
    "    </method>"
    "    <method name='OnDefaultAdapterChanged'>"
    "      <arg type='i' name='hci' direction='in'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static const gchar *fu_floss_backend_adapter_introspection_xml =
    "<node>"
    "  <interface name='org.chromium.bluetooth.BluetoothCallback'>"
    "    <method name='OnBondStateChanged'>"
    "      <arg type='u' name='status' direction='in'/>"
    "      <arg type='s' name='address' direction='in'/>"
    "      <arg type='u' name='state' direction='in'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static const gchar *fu_floss_backend_conn_introspection_xml =
    "<node>"
    "  <interface name='org.chromium.bluetooth.BluetoothConnectionCallback'>"
    "    <method name='OnDeviceConnected'>"
    "      <arg type='a{sv}' name='remote_device' direction='in'/>"
    "    </method>"
    "    <method name='OnDeviceDisconnected'>"
    "      <arg type='a{sv}' name='remote_device' direction='in'/>"
    "    </method>"
    "    <method name='OnDeviceConnectionFailed'>"
    "      <arg type='a{sv}' name='remote_device' direction='in'/>"
    "      <arg type='u' name='status' direction='in'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static const GDBusInterfaceVTable fu_floss_backend_manager_vtable = {
    .method_call = fu_floss_backend_manager_method_call,
};

static const GDBusInterfaceVTable fu_floss_backend_adapter_vtable = {
    .method_call = fu_floss_backend_adapter_method_call,
};

static guint
fu_floss_backend_register_object(FuFlossBackend *self,
				 const gchar *introspection_xml,
				 const gchar *path,
				 const GDBusInterfaceVTable *vtable,
				 GError **error)
{
	GDBusConnection *connection = g_dbus_proxy_get_connection(self->proxy_manager);
	guint registration_id;
	g_autoptr(GDBusNodeInfo) node_info = NULL;

	node_info = g_dbus_node_info_new_for_xml(introspection_xml, error);
	if (node_info == NULL)
		return 0;
	registration_id = g_dbus_connection_register_object(connection,
							    path,
							    node_info->interfaces[0],
							    vtable,
							    self,
							    NULL,
							    error);
	return registration_id;
}

static void
fu_floss_backend_unregister_object(FuFlossBackend *self, guint *registration_id)
{
	if (*registration_id != 0 && self->proxy_manager != NULL) {
		g_dbus_connection_unregister_object(
		    g_dbus_proxy_get_connection(self->proxy_manager),
		    *registration_id);
	}
	*registration_id = 0;
}

static GDBusProxy *
fu_floss_backend_create_adapter_proxy(FuFlossBackend *self,
				      const gchar *kind,
				      const gchar *interface_name,
				      GError **error)
{
	GDBusProxy *proxy;
	g_autofree gchar *object_path =
	    g_strdup_printf("/org/chromium/bluetooth/hci%i/%s", (gint)self->hci, kind);

	proxy = g_dbus_proxy_new_sync(g_dbus_proxy_get_connection(self->proxy_manager),
				      G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES |
					  G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS,
				      NULL,
				      "org.chromium.bluetooth",
				      object_path,
				      interface_name,
				      NULL,
				      error);
	if (proxy == NULL) {
		g_prefix_error(error, "failed to connect to %s: ", interface_name);
		return NULL;
	}
	g_dbus_proxy_set_default_timeout(proxy, FU_FLOSS_BACKEND_PROXY_TIMEOUT);
	return proxy;
}

static gboolean
fu_floss_backend_ensure_adapter(FuFlossBackend *self, GError **error)
{
	if (self->proxy_adapter != NULL)
		return TRUE;
	self->proxy_adapter =
	    fu_floss_backend_create_adapter_proxy(self,
						  "adapter",
						  "org.chromium.bluetooth.Bluetooth",
						  error);
	if (self->proxy_adapter == NULL)
		return FALSE;
	self->proxy_gatt =
	    fu_floss_backend_create_adapter_proxy(self,
						  "gatt",
						  "org.chromium.bluetooth.BluetoothGatt",
						  error);
	if (self->proxy_gatt == NULL)
		return FALSE;

	/* get told about devices that bond, connect or disconnect */
	if (self->use_hotplug) {
		g_autofree gchar *path_adapter = NULL;
		g_autofree gchar *path_conn = NULL;
		g_autoptr(GVariant) val_adapter = NULL;
		g_autoptr(GVariant) val_conn = NULL;

		path_adapter =
		    g_strdup_printf("/org/freedesktop/fwupd/floss/hci%i/callback", (gint)self->hci);
		self->registration_adapter_id =
		    fu_floss_backend_register_object(self,
						     fu_floss_backend_adapter_introspection_xml,
						     path_adapter,
						     &fu_floss_backend_adapter_vtable,
						     error);
		if (self->registration_adapter_id == 0)
			return FALSE;
		val_adapter = g_dbus_proxy_call_sync(self->proxy_adapter,
						     "RegisterCallback",
						     g_variant_new("(o)", path_adapter),
						     G_DBUS_CALL_FLAGS_NONE,
						     -1,
						     NULL,
						     error);
		if (val_adapter == NULL) {
			g_prefix_error_literal(error, "failed to call RegisterCallback: ");
			return FALSE;
		}

		path_conn =
		    g_strdup_printf("/org/freedesktop/fwupd/floss/hci%i/connection_callback",
				    (gint)self->hci);
		self->registration_conn_id =
		    fu_floss_backend_register_object(self,
						     fu_floss_backend_conn_introspection_xml,
						     path_conn,
						     &fu_floss_backend_adapter_vtable,
						     error);
		if (self->registration_conn_id == 0)
			return FALSE;
		val_conn = g_dbus_proxy_call_sync(self->proxy_adapter,
						  "RegisterConnectionCallback",
						  g_variant_new("(o)", path_conn),
						  G_DBUS_CALL_FLAGS_NONE,
						  -1,
						  NULL,
						  error);
		if (val_conn == NULL) {
			g_prefix_error_literal(error,
					       "failed to call RegisterConnectionCallback: ");
			return FALSE;
		}
	}

	/* success */
	return TRUE;
}

static void
fu_floss_backend_teardown_adapter(FuFlossBackend *self)
{
	GPtrArray *devices = fu_backend_get_devices(FU_BACKEND(self));
	g_autoptr(GPtrArray) devices_copy = g_ptr_array_new_full(devices->len, g_object_unref);

	/* remove all devices added by this backend */
	for (guint i = 0; i < devices->len; i++)
		g_ptr_array_add(devices_copy, g_object_ref(g_ptr_array_index(devices, i)));
	for (guint i = 0; i < devices_copy->len; i++) {
		FuDevice *device_tmp = g_ptr_array_index(devices_copy, i);
		fu_backend_device_removed(FU_BACKEND(self), device_tmp);
	}

	fu_floss_backend_unregister_object(self, &self->registration_adapter_id);
	fu_floss_backend_unregister_object(self, &self->registration_conn_id);
	g_clear_object(&self->proxy_adapter);
	g_clear_object(&self->proxy_gatt);
}

static gboolean
fu_floss_backend_enumerate_devices(FuFlossBackend *self, GError **error)
{
	g_autoptr(GVariant) val = NULL;
	g_autoptr(GVariant) devices = NULL;

	val = g_dbus_proxy_call_sync(self->proxy_adapter,
				     "GetBondedDevices",
				     NULL,
				     G_DBUS_CALL_FLAGS_NONE,
				     -1,
				     NULL,
				     error);
	if (val == NULL) {
		g_prefix_error_literal(error, "failed to call GetBondedDevices: ");
		return FALSE;
	}
	if (!g_variant_is_of_type(val, G_VARIANT_TYPE("(aa{sv})"))) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "GetBondedDevices returned %s, expected (aa{sv})",
			    g_variant_get_type_string(val));
		return FALSE;
	}
	devices = g_variant_get_child_value(val, 0);
	for (gsize i = 0; i < g_variant_n_children(devices); i++) {
		g_autoptr(GVariant) dict = g_variant_get_child_value(devices, i);
		g_autofree gchar *address = fu_floss_backend_remote_device_get_address(dict);
		g_autofree gchar *name = fu_floss_backend_remote_device_get_name(dict);

		if (address == NULL) {
			g_debug("no address for bonded device, ignoring");
			continue;
		}
		fu_floss_backend_maybe_add_device(self, address, name);
	}

	/* success */
	return TRUE;
}

typedef struct {
	GDBusProxy *proxy;
	GMainLoop *loop;
	GError **error;
	GCancellable *cancellable;
	guint timeout_id;
} FuFlossBackendHelper;

static void
fu_floss_backend_helper_free(FuFlossBackendHelper *helper)
{
	if (helper->proxy != NULL)
		g_object_unref(helper->proxy);
	if (helper->timeout_id != 0)
		g_source_remove(helper->timeout_id);
	g_cancellable_cancel(helper->cancellable);
	g_object_unref(helper->cancellable);
	g_main_loop_unref(helper->loop);
	g_free(helper);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FuFlossBackendHelper, fu_floss_backend_helper_free)

static void
fu_floss_backend_connect_cb(GObject *source_object, GAsyncResult *res, gpointer user_data)
{
	FuFlossBackendHelper *helper = (FuFlossBackendHelper *)user_data;
	helper->proxy = g_dbus_proxy_new_for_bus_finish(res, helper->error);
	g_main_loop_quit(helper->loop);
}

static gboolean
fu_floss_backend_timeout_cb(gpointer user_data)
{
	FuFlossBackendHelper *helper = (FuFlossBackendHelper *)user_data;
	g_cancellable_cancel(helper->cancellable);
	helper->timeout_id = 0;
	return G_SOURCE_REMOVE;
}

static gboolean
fu_floss_backend_setup(FuBackend *backend,
		       FuBackendSetupFlags flags,
		       FuProgress *progress,
		       GError **error)
{
	FuFlossBackend *self = FU_FLOSS_BACKEND(backend);
	gboolean enabled = FALSE;
	g_autoptr(FuFlossBackendHelper) helper = g_new0(FuFlossBackendHelper, 1);
	g_autoptr(GVariant) val_default = NULL;
	g_autoptr(GVariant) val_enabled = NULL;

	/* in some circumstances the Floss daemon will just hang... do not wait
	 * forever and make fwupd startup also fail */
	helper->error = error;
	helper->loop = g_main_loop_new(NULL, FALSE);
	helper->cancellable = g_cancellable_new();
	helper->timeout_id =
	    g_timeout_add(FU_FLOSS_BACKEND_TIMEOUT, fu_floss_backend_timeout_cb, helper);
	g_dbus_proxy_new_for_bus(G_BUS_TYPE_SYSTEM,
				 G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES |
				     G_DBUS_PROXY_FLAGS_DO_NOT_CONNECT_SIGNALS |
				     G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
				 NULL,
				 "org.chromium.bluetooth.Manager",
				 "/org/chromium/bluetooth/Manager",
				 "org.chromium.bluetooth.Manager",
				 helper->cancellable,
				 fu_floss_backend_connect_cb,
				 helper);
	g_main_loop_run(helper->loop);
	if (helper->proxy == NULL)
		return FALSE;
	self->proxy_manager = g_steal_pointer(&helper->proxy);
	g_dbus_proxy_set_default_timeout(self->proxy_manager, FU_FLOSS_BACKEND_PROXY_TIMEOUT);

	/* this fails if the Floss daemon is not running */
	val_default = g_dbus_proxy_call_sync(self->proxy_manager,
					     "GetDefaultAdapter",
					     NULL,
					     G_DBUS_CALL_FLAGS_NONE,
					     -1,
					     NULL,
					     error);
	if (val_default == NULL) {
		g_prefix_error_literal(error, "failed to call GetDefaultAdapter: ");
		return FALSE;
	}
	if (!fu_floss_backend_variant_get_child_int32(val_default, 0, &self->hci)) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "GetDefaultAdapter returned %s, expected (i)",
			    g_variant_get_type_string(val_default));
		return FALSE;
	}

	/* get told when adapters are enabled, disabled or switched */
	self->use_hotplug = (flags & FU_BACKEND_SETUP_FLAG_USE_HOTPLUG) > 0;
	if (self->use_hotplug) {
		g_autoptr(GVariant) val_register = NULL;
		self->registration_manager_id = fu_floss_backend_register_object(
		    self,
		    fu_floss_backend_manager_introspection_xml,
		    "/org/freedesktop/fwupd/floss/manager_callback",
		    &fu_floss_backend_manager_vtable,
		    error);
		if (self->registration_manager_id == 0)
			return FALSE;
		val_register = g_dbus_proxy_call_sync(
		    self->proxy_manager,
		    "RegisterCallback",
		    g_variant_new("(o)", "/org/freedesktop/fwupd/floss/manager_callback"),
		    G_DBUS_CALL_FLAGS_NONE,
		    -1,
		    NULL,
		    error);
		if (val_register == NULL) {
			g_prefix_error_literal(error, "failed to call RegisterCallback: ");
			return FALSE;
		}
	}

	/* the adapter might be disabled now and enabled later */
	val_enabled = g_dbus_proxy_call_sync(self->proxy_manager,
					     "GetAdapterEnabled",
					     g_variant_new("(i)", self->hci),
					     G_DBUS_CALL_FLAGS_NONE,
					     -1,
					     NULL,
					     error);
	if (val_enabled == NULL) {
		g_prefix_error_literal(error, "failed to call GetAdapterEnabled: ");
		return FALSE;
	}
	if (!g_variant_is_of_type(val_enabled, G_VARIANT_TYPE("(b)"))) {
		g_set_error(error,
			    FWUPD_ERROR,
			    FWUPD_ERROR_INVALID_DATA,
			    "GetAdapterEnabled returned %s, expected (b)",
			    g_variant_get_type_string(val_enabled));
		return FALSE;
	}
	g_variant_get(val_enabled, "(b)", &enabled);
	if (!enabled) {
		g_info("adapter hci%i not enabled", (gint)self->hci);
		return TRUE;
	}
	return fu_floss_backend_ensure_adapter(self, error);
}

static gboolean
fu_floss_backend_coldplug(FuBackend *backend, FuProgress *progress, GError **error)
{
	FuFlossBackend *self = FU_FLOSS_BACKEND(backend);

	/* the adapter was not enabled */
	if (self->proxy_adapter == NULL)
		return TRUE;
	return fu_floss_backend_enumerate_devices(self, error);
}

static void
fu_floss_backend_finalize(GObject *object)
{
	FuFlossBackend *self = FU_FLOSS_BACKEND(object);

	fu_floss_backend_unregister_object(self, &self->registration_adapter_id);
	fu_floss_backend_unregister_object(self, &self->registration_conn_id);
	fu_floss_backend_unregister_object(self, &self->registration_manager_id);
	if (self->proxy_adapter != NULL)
		g_object_unref(self->proxy_adapter);
	if (self->proxy_gatt != NULL)
		g_object_unref(self->proxy_gatt);
	if (self->proxy_manager != NULL)
		g_object_unref(self->proxy_manager);
	G_OBJECT_CLASS(fu_floss_backend_parent_class)->finalize(object);
}

static void
fu_floss_backend_init(FuFlossBackend *self)
{
}

static void
fu_floss_backend_class_init(FuFlossBackendClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	FuBackendClass *backend_class = FU_BACKEND_CLASS(klass);

	object_class->finalize = fu_floss_backend_finalize;
	backend_class->setup = fu_floss_backend_setup;
	backend_class->coldplug = fu_floss_backend_coldplug;
}

FuBackend *
fu_floss_backend_new(FuContext *ctx)
{
	return FU_BACKEND(g_object_new(FU_TYPE_FLOSS_BACKEND,
				       "name",
				       "floss",
				       "context",
				       ctx,
				       "device-gtype",
				       FU_TYPE_FLOSS_DEVICE,
				       NULL));
}
