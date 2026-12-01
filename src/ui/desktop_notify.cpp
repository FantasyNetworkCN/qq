#include "desktop_notify.h"

#include <dbus/dbus.h>

namespace qq::ui {
namespace {
void appendStringHint(DBusMessageIter &hints, const char *name,
                      const char *value)
{
    DBusMessageIter entry;
    DBusMessageIter variant;
    dbus_message_iter_open_container(
        &hints, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name);
    dbus_message_iter_open_container(
        &entry, DBUS_TYPE_VARIANT, DBUS_TYPE_STRING_AS_STRING, &variant);
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &value);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(&hints, &entry);
}

void appendImageHint(DBusMessageIter &hints, const NotificationImage &image)
{
    if (image.width <= 0 || image.height <= 0
        || image.rgba.size()
            != static_cast<std::size_t>(image.width) * image.height * 4) {
        return;
    }
    DBusMessageIter entry;
    DBusMessageIter variant;
    DBusMessageIter structure;
    DBusMessageIter bytes;
    const char *name = "image-data";
    dbus_message_iter_open_container(
        &hints, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name);
    dbus_message_iter_open_container(
        &entry, DBUS_TYPE_VARIANT, "(iiibiiay)", &variant);
    dbus_message_iter_open_container(
        &variant, DBUS_TYPE_STRUCT, nullptr, &structure);
    const dbus_int32_t width = image.width;
    const dbus_int32_t height = image.height;
    const dbus_int32_t stride = image.width * 4;
    const dbus_bool_t hasAlpha = TRUE;
    const dbus_int32_t bitsPerSample = 8;
    const dbus_int32_t channels = 4;
    dbus_message_iter_append_basic(&structure, DBUS_TYPE_INT32, &width);
    dbus_message_iter_append_basic(&structure, DBUS_TYPE_INT32, &height);
    dbus_message_iter_append_basic(&structure, DBUS_TYPE_INT32, &stride);
    dbus_message_iter_append_basic(&structure, DBUS_TYPE_BOOLEAN, &hasAlpha);
    dbus_message_iter_append_basic(
        &structure, DBUS_TYPE_INT32, &bitsPerSample);
    dbus_message_iter_append_basic(&structure, DBUS_TYPE_INT32, &channels);
    dbus_message_iter_open_container(
        &structure, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE_AS_STRING, &bytes);
    for (const std::uint8_t byte : image.rgba) {
        dbus_message_iter_append_basic(&bytes, DBUS_TYPE_BYTE, &byte);
    }
    dbus_message_iter_close_container(&structure, &bytes);
    dbus_message_iter_close_container(&variant, &structure);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(&hints, &entry);
}
} // namespace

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
                             std::uint32_t replacesId,
                             const NotificationImage *image)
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
    appendStringHint(hints, "desktop-entry", "qq");
    appendStringHint(hints, "category", "im.received");
    if (image) appendImageHint(hints, *image);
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
