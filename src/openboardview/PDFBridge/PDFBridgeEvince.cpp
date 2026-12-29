#include "PDFBridgeEvince.h"

#include <SDL.h>

PDFBridgeEvince::PDFBridgeEvince() {
}

PDFBridgeEvince::~PDFBridgeEvince() {
	CloseDocument();
	g_clear_object(&dbusConnection);
}

void PDFBridgeEvince::OnSignal(GDBusProxy *proxy, gchar *senderName, gchar *signalName, GVariant *parameters, gpointer userData) {
	auto &pdfBridge = *reinterpret_cast<PDFBridgeEvince*>(userData); // Unsafe, not much we can do about it since gdbus doesn't provide a proper C++11 API with functors for callback

	SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "PDFBridgeEvince Signal: '%s' from '%s'", signalName, senderName);

	if (std::string{signalName} == "SelectionChanged") {
		gchar *selectedText = nullptr;
		g_variant_get(parameters, "(s)", &selectedText);

		SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "PDFBridgeEvince SelectionChanged: '%s'", selectedText);

		pdfBridge.selection = selectedText;
		g_free(selectedText);
	}
}

bool PDFBridgeEvince::HasNewSelection() {
	auto oldSelection = selection;

	// Process signals
	g_main_context_iteration(g_main_context_default(), false);

	if (oldSelection != selection) {
		return true;
	} else {
		return false;
	}
}

std::string PDFBridgeEvince::GetSelection() const {
	return selection;
}

namespace {
struct EvinceDBusNames {
	const char *daemonName;
	const char *daemonPath;
	const char *applicationPath;
	const char *applicationInterface;
	const char *windowPath;
	const char *windowInterface;
};

// The OpenBoardView 48.1 Flatpak still uses lowercase D-Bus names.
// Stock builds can use either namespace, so verify viewer capabilities.
const EvinceDBusNames kEndpoints[] = {
    {"org.gnome.evince.Daemon", "/org/gnome/evince/Daemon", "/org/gnome/evince/Evince", "org.gnome.evince.Application", "/org/gnome/evince/Window/0", "org.gnome.evince.Window"},
    {"org.gnome.Evince.Daemon", "/org/gnome/Evince/Daemon", "/org/gnome/Evince/Evince", "org.gnome.Evince.Application", "/org/gnome/Evince/Window/0", "org.gnome.Evince.Window"},
};

bool hasSignature(GDBusArgInfo **args, const char *signature) {
	for (; *signature; ++signature, ++args) {
		if (!args || !*args || (*args)->signature[0] != *signature || (*args)->signature[1] != 0)
			return false;
	}
	return !args || !*args;
}

GDBusProxy *compatibleWindow(GDBusConnection *bus, const char *owner, const char *path, const char *iface) {
	GVariant *reply = g_dbus_connection_call_sync(bus, owner, path, "org.freedesktop.DBus.Introspectable", "Introspect", nullptr,
	    G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, nullptr);
	if (!reply)
		return nullptr;
	const gchar *xml;
	g_variant_get(reply, "(&s)", &xml);
	GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(xml, nullptr);
	GDBusProxy *proxy = nullptr;
	if (node) {
		GDBusInterfaceInfo *info = g_dbus_node_info_lookup_interface(node, iface);
		if (info) {
			GDBusMethodInfo *search = g_dbus_interface_info_lookup_method(info, "Search");
			GDBusSignalInfo *selection = g_dbus_interface_info_lookup_signal(info, "SelectionChanged");
			if (search && hasSignature(search->in_args, "sbb") && hasSignature(search->out_args, "") && selection && hasSignature(selection->args, "s"))
				proxy = g_dbus_proxy_new_sync(bus, static_cast<GDBusProxyFlags>(G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START | G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES), info, owner, path, iface, nullptr, nullptr);
		}
		g_dbus_node_info_unref(node);
	}
	g_variant_unref(reply);
	return proxy;
}

GDBusProxy *findWindow(GDBusConnection *bus, const EvinceDBusNames &ep, const char *uri, bool spawn, bool &foundDocument) {
	GVariant *reply = g_dbus_connection_call_sync(bus, ep.daemonName, ep.daemonPath, ep.daemonName, "FindDocument",
	    g_variant_new("(sb)", uri, spawn), G_VARIANT_TYPE("(s)"), spawn ? G_DBUS_CALL_FLAGS_NONE : G_DBUS_CALL_FLAGS_NO_AUTO_START,
	    spawn ? 10000 : 500, nullptr, nullptr);
	if (!reply)
		return nullptr;
	const gchar *owner;
	g_variant_get(reply, "(&s)", &owner);
	GDBusProxy *proxy = nullptr;
	if (g_dbus_is_unique_name(owner)) {
		foundDocument = true;
		SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "PDFBridgeEvince FindDocument owner: %s (%s)", owner, ep.daemonName);
		// The document can be in a window other than Window/0.
		GVariant *windows = g_dbus_connection_call_sync(bus, owner, ep.applicationPath, ep.applicationInterface, "GetWindowList", nullptr,
		    G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 1000, nullptr, nullptr);
		if (windows) {
			GVariant *paths = g_variant_get_child_value(windows, 0);
			GVariantIter iter;
			g_variant_iter_init(&iter, paths);
			const gchar *path;
			while (!proxy && g_variant_iter_next(&iter, "&o", &path))
				proxy = compatibleWindow(bus, owner, path, ep.windowInterface);
			g_variant_unref(paths);
			g_variant_unref(windows);
		} else {
			proxy = compatibleWindow(bus, owner, ep.windowPath, ep.windowInterface);
		}
	}
	g_variant_unref(reply);
	return proxy;
}

// The 10.0.0 release bundle has ref app/org.gnome.Evince/x86_64/master,
// while the source manifest declares branch 48.1. Never use the unqualified
// app ID (Flathub's stock stable branch can be installed alongside these).
bool launchCustomFlatpak(const char *path) {
	gchar flatpak[] = "flatpak", info[] = "info", run[] = "run";
	gchar released[] = "org.gnome.Evince//master", rebuilt[] = "org.gnome.Evince//48.1";
	gchar *refs[] = {released, rebuilt};
	for (auto *ref : refs) {
		gchar *check[] = {flatpak, info, ref, nullptr};
		gint status = -1;
		if (!g_spawn_sync(nullptr, check, nullptr, static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
		    nullptr, nullptr, nullptr, nullptr, &status, nullptr) || status != 0)
			continue;
		gchar *launch[] = {flatpak, run, ref, const_cast<gchar *>(path), nullptr};
		if (g_spawn_async(nullptr, launch, nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr, nullptr, nullptr))
			return true;
	}
	return false;
}
} // namespace

void PDFBridgeEvince::OpenDocument(const PDFFile &pdfFile) {
	CloseDocument();
	auto pdfPath = pdfFile.getPath();
	if (pdfPath.empty() || !filesystem::exists(pdfPath)) { // PDF file does not exist, do not attempt to load
		SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "PDFBridgeEvince: PDF file '%s' does not exist", pdfPath.string().c_str());
		return;
	}
	GError *error = nullptr;
	if (!dbusConnection)
		dbusConnection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
	if (!dbusConnection) {
		SDL_LogError(SDL_LOG_CATEGORY_ERROR, "PDFBridgeEvince could not connect to D-Bus: %s", error ? error->message : "unknown error");
		g_clear_error(&error);
		return;
	}
	std::string canonicalPath = filesystem::canonical(pdfPath).string();
	GFile *file = g_file_new_for_path(canonicalPath.c_str());
	gchar *uri = g_file_get_uri(file);
	g_object_unref(file);
	bool found[sizeof(kEndpoints) / sizeof(kEndpoints[0])] = {};

	// Reuse a compatible window without activating a stock daemon.
	auto probe = [&]() {
		for (size_t i = 0; i < sizeof(kEndpoints) / sizeof(kEndpoints[0]); ++i) {
			windowProxy = findWindow(dbusConnection, kEndpoints[i], uri, false, found[i]);
			if (windowProxy)
				return;
		}
	};
	probe();
	if (!windowProxy && launchCustomFlatpak(canonicalPath.c_str())) {
		const gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
		do {
			probe();
			if (windowProxy)
				break;
			g_usleep(100 * 1000);
		} while (g_get_monotonic_time() < deadline);
	} else if (!windowProxy) {
		// Keep native Evince opening working, including old custom builds.
		for (size_t i = 0; i < sizeof(kEndpoints) / sizeof(kEndpoints[0]); ++i) {
			if (found[i]) // This daemon already returned an incompatible viewer.
				continue;
			windowProxy = findWindow(dbusConnection, kEndpoints[i], uri, true, found[i]);
			if (windowProxy)
				break;
		}
	}
	g_free(uri);
	if (windowProxy)
		g_signal_connect(windowProxy, "g-signal", G_CALLBACK(&PDFBridgeEvince::OnSignal), this);
	else
		SDL_LogError(SDL_LOG_CATEGORY_ERROR, "PDFBridgeEvince: no compatible PDF window (Search and SelectionChanged). Linked search requires custom Evince. If stock Evince shares its D-Bus name, close the conflicting viewer and retry.");
}

void PDFBridgeEvince::CloseDocument() {
	/* No way to close document in Evince for now so just clean state up */

	g_clear_object(&windowProxy);
	selection.clear();
}

void PDFBridgeEvince::DocumentSearch(const std::string &str, bool wholeWordsOnly, bool caseSensitive) {
	GError *error = nullptr;

	if (dbusConnection == nullptr) {
		SDL_LogError(SDL_LOG_CATEGORY_ERROR, "PDFBridgeEvince: DBUS not connected");
		return;
	}

	if (windowProxy == nullptr) {
		SDL_LogError(SDL_LOG_CATEGORY_ERROR, "PDFBridgeEvince attempting Search without any document open");
		return;
	}

	GVariant *reply = g_dbus_proxy_call_sync(windowProxy, "Search", g_variant_new("(sbb)", str.c_str(), wholeWordsOnly, caseSensitive), G_DBUS_CALL_FLAGS_NONE, 5000/*5 seconds timeout*/, NULL, &error);

	if (reply)
		g_variant_unref(reply);
	if (error) {
		SDL_LogError(SDL_LOG_CATEGORY_ERROR, "PDFBridgeEvince Search error: %s", error->message);
		g_error_free(error);
		error = nullptr;
	}
}
