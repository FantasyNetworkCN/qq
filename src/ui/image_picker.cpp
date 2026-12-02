#include "image_picker.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <dbus/dbus.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <string>
#include <unistd.h>

namespace qq::ui {
namespace {
constexpr std::size_t maxImageBytes = 8 * 1024 * 1024;

bool analyzeImage(const std::vector<std::uint8_t> &bytes,
                  std::uint32_t &format, std::uint32_t &width,
                  std::uint32_t &height)
{
    if (bytes.size() >= 24 && bytes[0] == 0x89 && bytes[1] == 'P'
        && bytes[2] == 'N' && bytes[3] == 'G') {
        format = 1001;
        width = (static_cast<std::uint32_t>(bytes[16]) << 24)
            | (static_cast<std::uint32_t>(bytes[17]) << 16)
            | (static_cast<std::uint32_t>(bytes[18]) << 8) | bytes[19];
        height = (static_cast<std::uint32_t>(bytes[20]) << 24)
            | (static_cast<std::uint32_t>(bytes[21]) << 16)
            | (static_cast<std::uint32_t>(bytes[22]) << 8) | bytes[23];
        return width != 0 && height != 0;
    }
    if (bytes.size() >= 3 && bytes[0] == 0xff && bytes[1] == 0xd8
        && bytes[2] == 0xff) {
        std::size_t offset = 2;
        while (offset + 8 < bytes.size()) {
            if (bytes[offset] != 0xff) {
                ++offset;
                continue;
            }
            while (offset < bytes.size() && bytes[offset] == 0xff) ++offset;
            if (offset >= bytes.size()) break;
            const std::uint8_t marker = bytes[offset++];
            if (marker == 0xd8 || marker == 0xd9
                || (marker >= 0xd0 && marker <= 0xd7)) continue;
            if (offset + 2 > bytes.size()) break;
            const std::uint16_t length =
                (static_cast<std::uint16_t>(bytes[offset]) << 8)
                | bytes[offset + 1];
            if (length < 2) break;
            const bool startOfFrame =
                (marker >= 0xc0 && marker <= 0xc3)
                || (marker >= 0xc5 && marker <= 0xc7)
                || (marker >= 0xc9 && marker <= 0xcb)
                || (marker >= 0xcd && marker <= 0xcf);
            if (startOfFrame && offset + 7 <= bytes.size()) {
                height = (static_cast<std::uint32_t>(bytes[offset + 3]) << 8)
                    | bytes[offset + 4];
                width = (static_cast<std::uint32_t>(bytes[offset + 5]) << 8)
                    | bytes[offset + 6];
                format = 1000;
                return width != 0 && height != 0;
            }
            offset += length;
        }
        return false;
    }
    if (bytes.size() >= 10
        && (std::memcmp(bytes.data(), "GIF87a", 6) == 0
            || std::memcmp(bytes.data(), "GIF89a", 6) == 0)) {
        format = 2000;
        width = bytes[6] | (static_cast<std::uint32_t>(bytes[7]) << 8);
        height = bytes[8] | (static_cast<std::uint32_t>(bytes[9]) << 8);
        return width != 0 && height != 0;
    }
    if (bytes.size() >= 30 && std::memcmp(bytes.data(), "RIFF", 4) == 0
        && std::memcmp(bytes.data() + 8, "WEBP", 4) == 0) {
        if (std::memcmp(bytes.data() + 12, "VP8X", 4) == 0) {
            width = 1 + bytes[24] + (static_cast<std::uint32_t>(bytes[25]) << 8)
                + (static_cast<std::uint32_t>(bytes[26]) << 16);
            height = 1 + bytes[27] + (static_cast<std::uint32_t>(bytes[28]) << 8)
                + (static_cast<std::uint32_t>(bytes[29]) << 16);
            format = 1002;
            return true;
        }
        if (std::memcmp(bytes.data() + 12, "VP8 ", 4) == 0
            && bytes[23] == 0x9d && bytes[24] == 0x01 && bytes[25] == 0x2a) {
            width = (bytes[26] | (static_cast<std::uint32_t>(bytes[27]) << 8))
                & 0x3fff;
            height = (bytes[28] | (static_cast<std::uint32_t>(bytes[29]) << 8))
                & 0x3fff;
            format = 1002;
            return width != 0 && height != 0;
        }
    }
    if (bytes.size() >= 26 && bytes[0] == 'B' && bytes[1] == 'M') {
        const auto i32 = [&](std::size_t offset) {
            return static_cast<std::int32_t>(
                static_cast<std::uint32_t>(bytes[offset])
                | (static_cast<std::uint32_t>(bytes[offset + 1]) << 8)
                | (static_cast<std::uint32_t>(bytes[offset + 2]) << 16)
                | (static_cast<std::uint32_t>(bytes[offset + 3]) << 24));
        };
        const int w = i32(18);
        const int h = i32(22);
        width = static_cast<std::uint32_t>(std::abs(w));
        height = static_cast<std::uint32_t>(std::abs(h));
        format = 1005;
        return width != 0 && height != 0;
    }
    return false;
}

std::optional<PickedImage> readPickedFile(const std::string &path)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size == 0 || size > maxImageBytes) return std::nullopt;
    std::ifstream stream(path, std::ios::binary);
    PickedImage image;
    image.bytes.resize(static_cast<std::size_t>(size));
    if (!stream.read(reinterpret_cast<char *>(image.bytes.data()),
                     static_cast<std::streamsize>(image.bytes.size()))
        || !analyzeImage(image.bytes, image.pictureFormat,
                         image.width, image.height)) {
        return std::nullopt;
    }
    return image;
}

Atom addStringOption(DBusMessageIter &options, const char *name,
                     const std::string &value)
{
    DBusMessageIter entry;
    DBusMessageIter variant;
    dbus_message_iter_open_container(
        &options, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name);
    dbus_message_iter_open_container(
        &entry, DBUS_TYPE_VARIANT, DBUS_TYPE_STRING_AS_STRING, &variant);
    const char *text = value.c_str();
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &text);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(&options, &entry);
    return None;
}

void addBoolOption(DBusMessageIter &options, const char *name, bool value)
{
    DBusMessageIter entry;
    DBusMessageIter variant;
    dbus_message_iter_open_container(
        &options, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &name);
    dbus_message_iter_open_container(
        &entry, DBUS_TYPE_VARIANT, DBUS_TYPE_BOOLEAN_AS_STRING, &variant);
    const dbus_bool_t enabled = value ? TRUE : FALSE;
    dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &enabled);
    dbus_message_iter_close_container(&entry, &variant);
    dbus_message_iter_close_container(&options, &entry);
}

std::vector<std::string> responseUris(DBusMessage *response)
{
    std::vector<std::string> result;
    DBusMessageIter arguments;
    if (!dbus_message_iter_init(response, &arguments)) return result;
    if (dbus_message_iter_get_arg_type(&arguments) != DBUS_TYPE_UINT32) return result;
    dbus_uint32_t status = 1;
    dbus_message_iter_get_basic(&arguments, &status);
    if (status != 0 || !dbus_message_iter_next(&arguments)
        || dbus_message_iter_get_arg_type(&arguments) != DBUS_TYPE_ARRAY) {
        return result;
    }
    DBusMessageIter results;
    dbus_message_iter_recurse(&arguments, &results);
    while (dbus_message_iter_get_arg_type(&results) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry;
        dbus_message_iter_recurse(&results, &entry);
        const char *key = nullptr;
        dbus_message_iter_get_basic(&entry, &key);
        if (key && std::strcmp(key, "uris") == 0
            && dbus_message_iter_next(&entry)
            && dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
            DBusMessageIter variant;
            dbus_message_iter_recurse(&entry, &variant);
            if (dbus_message_iter_get_arg_type(&variant) == DBUS_TYPE_ARRAY) {
                DBusMessageIter uris;
                dbus_message_iter_recurse(&variant, &uris);
                while (dbus_message_iter_get_arg_type(&uris) == DBUS_TYPE_STRING) {
                    const char *uri = nullptr;
                    dbus_message_iter_get_basic(&uris, &uri);
                    if (uri) result.emplace_back(uri);
                    dbus_message_iter_next(&uris);
                }
            }
        }
        dbus_message_iter_next(&results);
    }
    return result;
}

std::string fileUriToPath(std::string uri)
{
    if (uri.rfind("file://", 0) != 0) return {};
    const std::size_t slash = uri.find('/', 7);
    if (slash == std::string::npos) return {};
    uri.erase(0, slash);
    std::string result;
    for (std::size_t index = 0; index < uri.size(); ++index) {
        if (uri[index] == '%' && index + 2 < uri.size()) {
            const auto hex = [](char value) -> int {
                if (value >= '0' && value <= '9') return value - '0';
                if (value >= 'a' && value <= 'f') return value - 'a' + 10;
                if (value >= 'A' && value <= 'F') return value - 'A' + 10;
                return -1;
            };
            const int high = hex(uri[index + 1]);
            const int low = hex(uri[index + 2]);
            if (high >= 0 && low >= 0) {
                result.push_back(static_cast<char>((high << 4) | low));
                index += 2;
                continue;
            }
        }
        result.push_back(uri[index]);
    }
    return result;
}

bool waitSelection(Display *display, Window requestor, Atom selection,
                   Atom target, Atom &property)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    while (std::chrono::steady_clock::now() < deadline) {
        pollfd descriptor{ConnectionNumber(display), POLLIN, 0};
        if (::poll(&descriptor, 1, 100) <= 0) continue;
        while (XPending(display)) {
            XEvent event;
            XNextEvent(display, &event);
            if (event.type == SelectionNotify
                && event.xselection.requestor == requestor
                && event.xselection.selection == selection
                && event.xselection.target == target) {
                property = event.xselection.property;
                return property != None;
            }
        }
    }
    return false;
}

std::optional<std::vector<std::uint8_t>> readSelectionProperty(
    Display *display, Window requestor, Atom property)
{
    Atom type = None;
    int format = 0;
    unsigned long count = 0;
    unsigned long remaining = 0;
    unsigned char *data = nullptr;
    if (XGetWindowProperty(
            display, requestor, property, 0, maxImageBytes / 4 + 1, False,
            AnyPropertyType, &type, &format, &count, &remaining, &data)
        != Success || type == None) {
        if (data) XFree(data);
        return std::nullopt;
    }
    if (type == XInternAtom(display, "INCR", False)) {
        XFree(data);
        XDeleteProperty(display, requestor, property);
        std::vector<std::uint8_t> result;
        const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(5000);
        while (std::chrono::steady_clock::now() < deadline) {
            pollfd descriptor{ConnectionNumber(display), POLLIN, 0};
            if (::poll(&descriptor, 1, 100) <= 0) continue;
            while (XPending(display)) {
                XEvent event;
                XNextEvent(display, &event);
                if (event.type != PropertyNotify
                    || event.xproperty.window != requestor
                    || event.xproperty.atom != property
                    || event.xproperty.state != PropertyNewValue) {
                    continue;
                }
                data = nullptr;
                type = None;
                format = 0;
                count = 0;
                remaining = 0;
                if (XGetWindowProperty(
                        display, requestor, property, 0,
                        maxImageBytes / 4 + 1, False, AnyPropertyType, &type,
                        &format, &count, &remaining, &data) != Success) {
                    continue;
                }
                XDeleteProperty(display, requestor, property);
                if (format == 8 && count > 0 && data
                    && result.size() + count <= maxImageBytes) {
                    result.insert(result.end(), data, data + count);
                }
                if (data) XFree(data);
                if (count == 0) return result;
            }
        }
        return std::nullopt;
    }
    std::vector<std::uint8_t> result;
    if (format == 8 && count > 0 && remaining == 0 && data
        && count <= maxImageBytes) {
        result.assign(data, data + count);
    }
    if (data) XFree(data);
    if (result.empty()) return std::nullopt;
    return result;
}
} // namespace

std::optional<PickedImage> imageFromUri(const std::string &uri)
{
    const std::string path = fileUriToPath(uri);
    return path.empty() ? std::nullopt : readPickedFile(path);
}

std::optional<PickedFile> fileFromUri(const std::string &uri)
{
    const std::string path = fileUriToPath(uri);
    if (path.empty() || path.find('\0') != std::string::npos) return {};
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) return {};
    const auto size = std::filesystem::file_size(path, error);
    if (error) return {};
    PickedFile result{path, std::filesystem::path(path).filename().string(), size};
    result.image = readPickedFile(path);
    return result;
}

std::vector<PickedFile> chooseFiles()
{
    DBusError error;
    dbus_error_init(&error);
    DBusConnection *connection =
        dbus_bus_get_private(DBUS_BUS_SESSION, &error);
    if (!connection) {
        dbus_error_free(&error);
        return {};
    }
    dbus_connection_set_exit_on_disconnect(connection, false);
    static unsigned counter = 0;
    const std::string token =
        "qq" + std::to_string(::getpid()) + "_" + std::to_string(++counter);
    DBusMessage *request = dbus_message_new_method_call(
        "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.FileChooser", "OpenFile");
    if (!request) {
        dbus_connection_close(connection);
        dbus_connection_unref(connection);
        return {};
    }
    DBusMessageIter arguments;
    DBusMessageIter options;
    const char *parent = "";
    const char *title = "发送文件或图片";
    dbus_message_iter_init_append(request, &arguments);
    dbus_message_iter_append_basic(&arguments, DBUS_TYPE_STRING, &parent);
    dbus_message_iter_append_basic(&arguments, DBUS_TYPE_STRING, &title);
    dbus_message_iter_open_container(
        &arguments, DBUS_TYPE_ARRAY, "{sv}", &options);
    addStringOption(options, "handle_token", token);
    addBoolOption(options, "modal", true);
    addBoolOption(options, "multiple", true);
    dbus_message_iter_close_container(&arguments, &options);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(
        connection, request, 2500, &error);
    dbus_message_unref(request);
    if (!reply) {
        dbus_error_free(&error);
        dbus_connection_close(connection);
        dbus_connection_unref(connection);
        return {};
    }
    const char *handle = nullptr;
    if (!dbus_message_get_args(reply, &error, DBUS_TYPE_OBJECT_PATH,
                               &handle, DBUS_TYPE_INVALID)) {
        dbus_error_free(&error);
        dbus_message_unref(reply);
        dbus_connection_close(connection);
        dbus_connection_unref(connection);
        return {};
    }
    const std::string requestPath = handle;
    dbus_message_unref(reply);

    const std::string rule =
        "type='signal',sender='org.freedesktop.portal.Desktop',"
        "interface='org.freedesktop.portal.Request',member='Response',path='"
        + requestPath + "'";
    dbus_bus_add_match(connection, rule.c_str(), &error);
    if (dbus_error_is_set(&error)) dbus_error_free(&error);
    dbus_connection_flush(connection);

    std::vector<std::string> uris;
    for (;;) {
        if (!dbus_connection_read_write(connection, 250)) break;
        while (DBusMessage *message = dbus_connection_pop_message(connection)) {
            if (dbus_message_is_signal(
                    message, "org.freedesktop.portal.Request", "Response")
                && requestPath == dbus_message_get_path(message)) {
                uris = responseUris(message);
                dbus_message_unref(message);
                goto response_received;
            }
            dbus_message_unref(message);
        }
    }
response_received:
    dbus_bus_remove_match(connection, rule.c_str(), nullptr);
    dbus_connection_flush(connection);
    dbus_connection_close(connection);
    dbus_connection_unref(connection);
    std::vector<PickedFile> files;
    for (const auto &uri : uris) {
        if (auto file = fileFromUri(uri)) {
            files.push_back(std::move(*file));
        }
    }
    return files;
}

std::vector<PickedImage> chooseImageFiles()
{
    std::vector<PickedImage> images;
    for (auto &file : chooseFiles()) {
        if (file.image) images.push_back(std::move(*file.image));
    }
    return images;
}

std::vector<PickedFile> clipboardFiles()
{
    Display *display = XOpenDisplay(nullptr);
    if (!display) return {};
    const Window requestor = XCreateSimpleWindow(
        display, DefaultRootWindow(display), 0, 0, 1, 1, 0, 0, 0);
    XSelectInput(display, requestor, PropertyChangeMask);
    const Atom selection = XInternAtom(display, "CLIPBOARD", False);
    const Atom property = XInternAtom(display, "QQ_CLIPBOARD_FILES", False);
    const Atom target = XInternAtom(display, "text/uri-list", False);
    XConvertSelection(display, selection, target, property, requestor, CurrentTime);
    XFlush(display);
    Atom received = None;
    std::vector<PickedFile> files;
    if (waitSelection(display, requestor, selection, target, received)) {
        if (const auto bytes = readSelectionProperty(display, requestor, received)) {
            std::string uris(bytes->begin(), bytes->end());
            std::size_t offset = 0;
            while (offset < uris.size()) {
                const auto end = uris.find_first_of("\r\n", offset);
                const auto uri = uris.substr(offset, end - offset);
                if (!uri.empty() && uri.front() != '#') {
                    if (auto file = fileFromUri(uri)) {
                        files.push_back(std::move(*file));
                    }
                }
                if (end == std::string::npos) break;
                offset = uris.find_first_not_of("\r\n", end);
                if (offset == std::string::npos) break;
            }
        }
    }
    XDestroyWindow(display, requestor);
    XCloseDisplay(display);
    return files;
}

std::optional<PickedImage> clipboardImage()
{
    Display *display = XOpenDisplay(nullptr);
    if (!display) return std::nullopt;
    const Window requestor = XCreateSimpleWindow(
        display, DefaultRootWindow(display), 0, 0, 1, 1, 0, 0, 0);
    XSelectInput(display, requestor, PropertyChangeMask);
    const Atom selection = XInternAtom(display, "CLIPBOARD", False);
    const Atom property = XInternAtom(display, "QQ_CLIPBOARD_IMAGE", False);
    constexpr const char *targets[] = {
        "image/png", "image/jpeg", "image/webp", "image/gif", "image/bmp",
    };
    std::optional<PickedImage> result;
    for (const char *targetName : targets) {
        const Atom target = XInternAtom(display, targetName, False);
        XDeleteProperty(display, requestor, property);
        XConvertSelection(display, selection, target, property,
                          requestor, CurrentTime);
        XFlush(display);
        Atom received = None;
        if (!waitSelection(display, requestor, selection, target, received)) {
            continue;
        }
        auto bytes = readSelectionProperty(display, requestor, received);
        if (!bytes) continue;
        PickedImage image;
        image.bytes = std::move(*bytes);
        if (!analyzeImage(image.bytes, image.pictureFormat,
                          image.width, image.height)) {
            continue;
        }
        result = std::move(image);
        break;
    }
    XDestroyWindow(display, requestor);
    XCloseDisplay(display);
    return result;
}

} // namespace qq::ui
