#include "desktop_notify.h"

#include <dbus/dbus.h>

namespace qq::ui {

DesktopNotifier::~DesktopNotifier()
{
    shutdown();
}

bool DesktopNotifier::connect()
{
    if (connection_) return true;
    if (attempted_) return false;
    attempted_ = true;
    DBusError error;
    dbus_error_init(&error);
    connection_ = dbus_bus_get_private(DBUS_BUS_SESSION, &error);
    if (!connection_) {
        dbus_error_free(&error);
        return false;
    }
    dbus_connection_set_exit_on_disconnect(connection_, false);
    return true;
}

void DesktopNotifier::notify(const std::string &title, const std::string &body,
                             std::uint32_t replacesId)
{
    if (!connect()) return;
    DBusMessage *message = dbus_message_new_method_call(
        "org.freedesktop.Notifications",
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications", "Notify");
    if (!message) return;

    DBusMessageIter arguments;
    DBusMessageIter strings;
    DBusMessageIter hints;
    dbus_message_iter_init_append(message, &arguments);
    const char *application = "QQ";
    const char *icon = "";
    const char *summary = title.c_str();
    const char *contents = body.c_str();
    const dbus_int32_t expiration = 6000;
    dbus_message_iter_append_basic(
        &arguments, DBUS_TYPE_STRING, &application);
    dbus_message_iter_append_basic(
        &arguments, DBUS_TYPE_UINT32, &replacesId);
    dbus_message_iter_append_basic(&arguments, DBUS_TYPE_STRING, &icon);
    dbus_message_iter_append_basic(&arguments, DBUS_TYPE_STRING, &summary);
    dbus_message_iter_append_basic(&arguments, DBUS_TYPE_STRING, &contents);
    dbus_message_iter_open_container(
        &arguments, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING_AS_STRING, &strings);
    dbus_message_iter_close_container(&arguments, &strings);
    dbus_message_iter_open_container(
        &arguments, DBUS_TYPE_ARRAY, "{sv}", &hints);
    dbus_message_iter_close_container(&arguments, &hints);
    dbus_message_iter_append_basic(
        &arguments, DBUS_TYPE_INT32, &expiration);

    DBusError error;
    dbus_error_init(&error);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(
        connection_, message, 1200, &error);
    if (reply) dbus_message_unref(reply);
    if (dbus_error_is_set(&error)) dbus_error_free(&error);
    dbus_message_unref(message);
}

void DesktopNotifier::shutdown()
{
    if (!connection_) return;
    dbus_connection_close(connection_);
    dbus_connection_unref(connection_);
    connection_ = nullptr;
}

} // namespace qq::ui
