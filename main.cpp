#include "qqloginapi.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/Xft/Xft.h>
#include <png.h>

#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr int kWidth = 420;
constexpr int kHeight = 540;
constexpr unsigned long kBackground = 0x17212b;
constexpr unsigned long kPanel = 0x242f3d;
constexpr unsigned long kAccent = 0x2aabee;
constexpr unsigned long kText = 0xf5f5f5;
constexpr unsigned long kMuted = 0xaeb9c4;

struct App
{
    Display *display = nullptr;
    Window window{};
    GC gc{};
    Visual *visual = nullptr;
    Colormap colormap{};
    XftDraw *textDraw = nullptr;
    XftFont *titleFont = nullptr;
    XftFont *bodyFont = nullptr;
    XftColor textColor{};
    XftColor mutedColor{};
    XftColor buttonColor{};
    XImage *qrImage = nullptr;
    std::vector<uint32_t> qrPixels;
    std::string title = "QQ 客户端扫码登录";
    std::string status = "正在加载客户端二维码…";
    QqLoginApi api;
};

unsigned long rgb(unsigned long value)
{
    return value;
}

void drawText(App &app, XftFont *font, XftColor &color, int x, int y, const std::string &text)
{
    XftDrawStringUtf8(app.textDraw, &color, font, x, y,
                      reinterpret_cast<const FcChar8 *>(text.c_str()),
                      static_cast<int>(text.size()));
}

void drawCenteredText(App &app, XftFont *font, XftColor &color, int y, const std::string &text)
{
    XGlyphInfo extents{};
    XftTextExtentsUtf8(app.display, font,
                       reinterpret_cast<const FcChar8 *>(text.c_str()),
                       static_cast<int>(text.size()), &extents);
    drawText(app, font, color, (kWidth - extents.xOff) / 2, y, text);
}

XImage *makeScaledQr(App &app, const std::vector<std::uint8_t> &encoded)
{
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, encoded.data(), encoded.size())) {
        return nullptr;
    }
    image.format = PNG_FORMAT_RGBA;
    std::vector<std::uint8_t> rgba(PNG_IMAGE_SIZE(image));
    if (!png_image_finish_read(&image, nullptr, rgba.data(), 0, nullptr)) {
        png_image_free(&image);
        return nullptr;
    }

    constexpr int side = 300;
    app.qrPixels.assign(side * side, 0xffffffffU);
    for (int y = 0; y < side; ++y) {
        const int sy = y * static_cast<int>(image.height) / side;
        for (int x = 0; x < side; ++x) {
            const int sx = x * static_cast<int>(image.width) / side;
            const std::size_t source =
                (static_cast<std::size_t>(sy) * image.width + sx) * 4;
            const std::uint32_t red = rgba[source];
            const std::uint32_t green = rgba[source + 1];
            const std::uint32_t blue = rgba[source + 2];
            app.qrPixels[static_cast<std::size_t>(y) * side + x] =
                (red << 16) | (green << 8) | blue;
        }
    }

    XImage *result = XCreateImage(app.display, app.visual, DefaultDepth(app.display, 0),
                                  ZPixmap, 0,
                                  reinterpret_cast<char *>(app.qrPixels.data()),
                                  side, side, 32, 0);
    if (result) {
        result->red_mask = 0xff0000;
        result->green_mask = 0xff00;
        result->blue_mask = 0xff;
    }
    png_image_free(&image);
    return result;
}

void render(App &app)
{
    XSetForeground(app.display, app.gc, rgb(kBackground));
    XFillRectangle(app.display, app.window, app.gc, 0, 0, kWidth, kHeight);

    XSetForeground(app.display, app.gc, rgb(kPanel));
    XFillRectangle(app.display, app.window, app.gc, 36, 84, 348, 352);
    drawCenteredText(app, app.titleFont, app.textColor, 52, app.title);

    if (app.qrImage) {
        XSetForeground(app.display, app.gc, 0xffffff);
        XFillRectangle(app.display, app.window, app.gc, 60, 100, 300, 300);
        XPutImage(app.display, app.window, app.gc, app.qrImage,
                  0, 0, 60, 100, 300, 300);
    } else {
        drawCenteredText(app, app.bodyFont, app.mutedColor, 255, "正在加载二维码…");
    }

    drawCenteredText(app, app.bodyFont, app.mutedColor, 428, app.status);

    XSetForeground(app.display, app.gc, rgb(kAccent));
    XFillRectangle(app.display, app.window, app.gc, 140, 458, 140, 38);
    drawCenteredText(app, app.bodyFont, app.buttonColor, 483, "刷新二维码");
    XFlush(app.display);
}

bool initX11(App &app)
{
    app.display = XOpenDisplay(nullptr);
    if (!app.display) {
        return false;
    }
    const int screen = DefaultScreen(app.display);
    app.visual = DefaultVisual(app.display, screen);
    app.colormap = DefaultColormap(app.display, screen);
    app.window = XCreateSimpleWindow(app.display, RootWindow(app.display, screen),
                                     0, 0, kWidth, kHeight, 0,
                                     BlackPixel(app.display, screen),
                                     rgb(kBackground));
    XStoreName(app.display, app.window, "QQ 客户端登录");
    XSelectInput(app.display, app.window,
                 ExposureMask | ButtonPressMask | KeyPressMask | StructureNotifyMask);
    app.gc = XCreateGC(app.display, app.window, 0, nullptr);
    app.textDraw = XftDrawCreate(app.display, app.window, app.visual, app.colormap);
    app.titleFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=18:weight=bold");
    app.bodyFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=11");
    if (!app.titleFont) {
        app.titleFont = XftFontOpenName(app.display, screen, "sans:size=18:weight=bold");
    }
    if (!app.bodyFont) {
        app.bodyFont = XftFontOpenName(app.display, screen, "sans:size=11");
    }
    XftColorAllocName(app.display, app.visual, app.colormap, "#f5f5f5", &app.textColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#aeb9c4", &app.mutedColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#ffffff", &app.buttonColor);

    Atom wmDelete = XInternAtom(app.display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(app.display, app.window, &wmDelete, 1);
    XMapWindow(app.display, app.window);
    return true;
}
} // namespace

int main()
{
    const char *home = std::getenv("HOME");
    std::string cache = std::string(home ? home : "/tmp") + "/.cache/qq-login-api";
    ::mkdir(cache.c_str(), 0700);
    ::chdir(cache.c_str());

    XInitThreads();
    std::promise<bool> uiReady;
    std::future<bool> uiReadyFuture = uiReady.get_future();
    std::thread uiThread([&uiReady] {
        App app;
        if (!initX11(app)) {
            uiReady.set_value(false);
            return;
        }
        app.api.onState = [&app](QqLoginApi::State, const std::string &message) {
            app.status = message;
            render(app);
        };
        app.api.onQrCode = [&app](std::vector<std::uint8_t> bytes, const std::string &) {
            if (app.qrImage) {
                app.qrImage->data = nullptr;
                XDestroyImage(app.qrImage);
                app.qrImage = nullptr;
            }
            app.qrImage = makeScaledQr(app, bytes);
            render(app);
        };
        app.api.onLogin = [&app](const std::string &) {
            app.status = "QQ 客户端登录成功，已获取登录票据";
            render(app);
        };
        if (!app.api.start()) {
            render(app);
            uiReady.set_value(true);
        } else {
            app.api.refresh();
            uiReady.set_value(true);
        }

        int x11Fd = ConnectionNumber(app.display);
        int nodeFd = app.api.eventFd();
        bool running = true;
        while (running) {
            pollfd fds[2] = {
                {x11Fd, POLLIN, 0},
                {nodeFd, POLLIN, 0},
            };
            if (::poll(fds, 2, -1) < 0) {
                break;
            }
            if (fds[1].revents & POLLIN) {
                app.api.readEvents();
            }
            while (XPending(app.display)) {
                XEvent event;
                XNextEvent(app.display, &event);
                if (event.type == Expose && event.xexpose.count == 0) {
                    render(app);
                } else if (event.type == ButtonPress) {
                    if (event.xbutton.x >= 140 && event.xbutton.x <= 280
                        && event.xbutton.y >= 458 && event.xbutton.y <= 496) {
                        app.api.refresh();
                    }
                } else if (event.type == KeyPress
                           && XLookupKeysym(&event.xkey, 0) == XK_Escape) {
                    running = false;
                } else if (event.type == ClientMessage) {
                    running = false;
                }
            }
        }

        app.api.shutdown();
        if (app.qrImage) {
            app.qrImage->data = nullptr;
            XDestroyImage(app.qrImage);
        }
        XftDrawDestroy(app.textDraw);
        XFreeGC(app.display, app.gc);
        XDestroyWindow(app.display, app.window);
        XCloseDisplay(app.display);
    });

    if (!uiReadyFuture.get()) {
        uiThread.join();
        return 1;
    }
    const int result = QqLoginApi::runNodeMain();
    uiThread.join();
    return result;
}
