#include "image_picker.h"

#include <gtk/gtk.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace qq::ui {
namespace {
constexpr std::size_t maxImageBytes = 8 * 1024 * 1024;

bool ensureGtk()
{
    static const bool ready = gtk_init_check(nullptr, nullptr) != FALSE;
    return ready;
}

std::uint32_t detectFormat(const std::vector<std::uint8_t> &bytes,
                           std::string *name = nullptr)
{
    if (bytes.size() >= 8 && bytes[0] == 0x89 && bytes[1] == 'P'
        && bytes[2] == 'N' && bytes[3] == 'G') {
        if (name) *name = "png";
        return 1001;
    }
    if (bytes.size() >= 3 && bytes[0] == 0xff && bytes[1] == 0xd8
        && bytes[2] == 0xff) {
        if (name) *name = "jpeg";
        return 1000;
    }
    if (bytes.size() >= 6
        && (std::memcmp(bytes.data(), "GIF87a", 6) == 0
            || std::memcmp(bytes.data(), "GIF89a", 6) == 0)) {
        if (name) *name = "gif";
        return 2000;
    }
    if (bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0
        && std::memcmp(bytes.data() + 8, "WEBP", 4) == 0) {
        if (name) *name = "webp";
        return 1002;
    }
    return 0;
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
                     static_cast<std::streamsize>(image.bytes.size()))) {
        return std::nullopt;
    }
    int width = 0;
    int height = 0;
    GdkPixbufFormat *format =
        gdk_pixbuf_get_file_info(path.c_str(), &width, &height);
    if (!format || width <= 0 || height <= 0) return std::nullopt;
    image.width = static_cast<std::uint32_t>(width);
    image.height = static_cast<std::uint32_t>(height);
    image.pictureFormat = detectFormat(image.bytes);
    if (image.pictureFormat == 0) {
        GError *loadError = nullptr;
        GdkPixbuf *pixbuf =
            gdk_pixbuf_new_from_file(path.c_str(), &loadError);
        if (!pixbuf) {
            if (loadError) g_error_free(loadError);
            return std::nullopt;
        }
        gchar *buffer = nullptr;
        gsize length = 0;
        const bool saved = gdk_pixbuf_save_to_buffer(
            pixbuf, &buffer, &length, "png", nullptr, nullptr);
        g_object_unref(pixbuf);
        if (!saved || length == 0 || length > maxImageBytes) {
            if (buffer) g_free(buffer);
            return std::nullopt;
        }
        image.bytes.assign(
            reinterpret_cast<std::uint8_t *>(buffer),
            reinterpret_cast<std::uint8_t *>(buffer) + length);
        image.pictureFormat = 1001;
        g_free(buffer);
    }
    return image;
}
} // namespace

std::optional<PickedImage> chooseImageFile()
{
    if (!ensureGtk()) return std::nullopt;
    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        "发送图片", nullptr, GTK_FILE_CHOOSER_ACTION_OPEN,
        "取消", GTK_RESPONSE_CANCEL, "发送", GTK_RESPONSE_ACCEPT, nullptr);
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "图片");
    gtk_file_filter_add_pixbuf_formats(filter);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
    std::optional<PickedImage> result;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        gchar *path =
            gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (path) {
            result = readPickedFile(path);
            g_free(path);
        }
    }
    gtk_widget_destroy(dialog);
    while (gtk_events_pending()) gtk_main_iteration_do(FALSE);
    return result;
}

std::optional<PickedImage> clipboardImage()
{
    if (!ensureGtk()) return std::nullopt;
    GtkClipboard *clipboard =
        gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    GdkPixbuf *pixbuf = gtk_clipboard_wait_for_image(clipboard);
    if (!pixbuf) return std::nullopt;
    gchar *buffer = nullptr;
    gsize length = 0;
    GError *error = nullptr;
    const bool saved = gdk_pixbuf_save_to_buffer(
        pixbuf, &buffer, &length, "png", &error, nullptr);
    PickedImage image;
    image.width = static_cast<std::uint32_t>(gdk_pixbuf_get_width(pixbuf));
    image.height = static_cast<std::uint32_t>(gdk_pixbuf_get_height(pixbuf));
    image.pictureFormat = 1001;
    g_object_unref(pixbuf);
    if (!saved || !buffer || length == 0 || length > maxImageBytes) {
        if (buffer) g_free(buffer);
        if (error) g_error_free(error);
        return std::nullopt;
    }
    image.bytes.assign(
        reinterpret_cast<std::uint8_t *>(buffer),
        reinterpret_cast<std::uint8_t *>(buffer) + length);
    g_free(buffer);
    return image;
}

} // namespace qq::ui
