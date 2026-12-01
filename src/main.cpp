#include "qqloginapi.h"
#include "qqsign.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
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
#include <string>
#include <string_view>
#include <vector>

namespace {
constexpr int kLoginWidth = 420;
constexpr int kLoginHeight = 540;
constexpr int kMainWidth = 960;
constexpr int kMainHeight = 640;
constexpr int kSidebarWidth = 292;
constexpr unsigned long kBackground = 0x17212b;
constexpr unsigned long kPanel = 0x242f3d;
constexpr unsigned long kAccent = 0x2aabee;
constexpr unsigned long kText = 0xf5f5f5;
constexpr unsigned long kMuted = 0xaeb9c4;
constexpr unsigned long kMainBackground = 0x0e1621;
constexpr unsigned long kMainPanel = 0x17212b;
constexpr unsigned long kDivider = 0x101a24;
constexpr unsigned long kSuccess = 0x4dcd5e;

enum class Page
{
    Login,
    Main,
};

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
    XftFont *heroFont = nullptr;
    XftColor textColor{};
    XftColor mutedColor{};
    XftColor buttonColor{};
    XftColor successColor{};
    XImage *qrImage = nullptr;
    std::vector<uint32_t> qrPixels;
    std::string title = "QQ 客户端扫码登录";
    std::string status = "正在加载客户端二维码…";
    std::string accountUin;
    std::string deviceName;
    Page page = Page::Login;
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
    drawText(app, font, color, (kLoginWidth - extents.xOff) / 2, y, text);
}

void fillRoundedRect(App &app, int x, int y, int width, int height,
                     int radius, unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XFillRectangle(app.display, app.window, app.gc,
                   x + radius, y, width - radius * 2, height);
    XFillRectangle(app.display, app.window, app.gc,
                   x, y + radius, width, height - radius * 2);
    XFillArc(app.display, app.window, app.gc, x, y,
             radius * 2, radius * 2, 90 * 64, 90 * 64);
    XFillArc(app.display, app.window, app.gc, x + width - radius * 2, y,
             radius * 2, radius * 2, 0, 90 * 64);
    XFillArc(app.display, app.window, app.gc, x, y + height - radius * 2,
             radius * 2, radius * 2, 180 * 64, 90 * 64);
    XFillArc(app.display, app.window, app.gc,
             x + width - radius * 2, y + height - radius * 2,
             radius * 2, radius * 2, 270 * 64, 90 * 64);
}

void fillCircle(App &app, int centerX, int centerY, int radius,
                unsigned long color)
{
    XSetForeground(app.display, app.gc, color);
    XFillArc(app.display, app.window, app.gc,
             centerX - radius, centerY - radius,
             radius * 2, radius * 2, 0, 360 * 64);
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

void renderLogin(App &app)
{
    XSetForeground(app.display, app.gc, rgb(kBackground));
    XFillRectangle(app.display, app.window, app.gc, 0, 0, kLoginWidth, kLoginHeight);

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

void renderMain(App &app)
{
    XSetForeground(app.display, app.gc, rgb(kMainBackground));
    XFillRectangle(app.display, app.window, app.gc, 0, 0, kMainWidth, kMainHeight);

    XSetForeground(app.display, app.gc, rgb(kMainPanel));
    XFillRectangle(app.display, app.window, app.gc, 0, 0, kSidebarWidth, kMainHeight);
    XSetForeground(app.display, app.gc, rgb(kDivider));
    XFillRectangle(app.display, app.window, app.gc,
                   kSidebarWidth - 1, 0, 1, kMainHeight);

    fillCircle(app, 34, 34, 18, kAccent);
    drawText(app, app.titleFont, app.buttonColor, 60, 41, "QQ");
    drawText(app, app.bodyFont, app.mutedColor, 16, 82, "当前账号");

    fillRoundedRect(app, 16, 96, kSidebarWidth - 32, 78, 14, kPanel);
    fillCircle(app, 50, 135, 24, kAccent);
    drawText(app, app.titleFont, app.buttonColor, 42, 142, "Q");
    drawText(app, app.titleFont, app.textColor, 86, 128, "QQ 用户");
    drawText(app, app.bodyFont, app.mutedColor, 86,
             151, app.accountUin.empty() ? "账号已登录" : "UIN  " + app.accountUin);

    drawText(app, app.bodyFont, app.mutedColor, 20, 208, "导航");
    fillRoundedRect(app, 16, 224, kSidebarWidth - 32, 48, 12, kAccent);
    drawText(app, app.titleFont, app.buttonColor, 34, 255, "消息");

    drawText(app, app.bodyFont, app.mutedColor, 34, 305, "联系人");
    drawText(app, app.bodyFont, app.mutedColor, 34, 351, "设置");

    fillRoundedRect(app, 16, kMainHeight - 100, kSidebarWidth - 32, 76, 14, kPanel);
    fillCircle(app, 39, kMainHeight - 62, 7, kSuccess);
    drawText(app, app.bodyFont, app.textColor, 55, kMainHeight - 57, "登录票据已保存");
    drawText(app, app.bodyFont, app.mutedColor, 31, kMainHeight - 34,
             "等待同步联系人与消息");

    XSetForeground(app.display, app.gc, rgb(kMainPanel));
    XFillRectangle(app.display, app.window, app.gc,
                   kSidebarWidth, 0, kMainWidth - kSidebarWidth, 64);
    XSetForeground(app.display, app.gc, rgb(kDivider));
    XFillRectangle(app.display, app.window, app.gc,
                   kSidebarWidth, 63, kMainWidth - kSidebarWidth, 1);
    drawText(app, app.titleFont, app.textColor, kSidebarWidth + 28, 40, "消息");
    drawText(app, app.bodyFont, app.mutedColor, kMainWidth - 260, 39,
             "设备 " + (app.deviceName.empty() ? std::string("QQ Linux")
                                               : app.deviceName));

    const int panelX = kSidebarWidth + 28;
    const int panelY = 92;
    const int panelWidth = kMainWidth - panelX - 28;
    const int panelHeight = kMainHeight - panelY - 28;
    fillRoundedRect(app, panelX, panelY, panelWidth, panelHeight, 18, kMainPanel);

    const int centerX = panelX + panelWidth / 2;
    fillCircle(app, centerX, panelY + 150, 54, kAccent);
    drawText(app, app.heroFont, app.buttonColor,
             centerX - 16, panelY + 168, "Q");

    const std::string welcome = "登录完成";
    XGlyphInfo extents{};
    XftTextExtentsUtf8(app.display, app.heroFont,
                       reinterpret_cast<const FcChar8 *>(welcome.c_str()),
                       static_cast<int>(welcome.size()), &extents);
    drawText(app, app.heroFont, app.textColor,
             centerX - extents.xOff / 2, panelY + 250, welcome);

    const std::string accountText =
        app.accountUin.empty() ? "QQ 账号已登录"
                               : "QQ " + app.accountUin + " 已登录";
    XftTextExtentsUtf8(app.display, app.titleFont,
                       reinterpret_cast<const FcChar8 *>(accountText.c_str()),
                       static_cast<int>(accountText.size()), &extents);
    drawText(app, app.titleFont, app.textColor,
             centerX - extents.xOff / 2, panelY + 290, accountText);

    const std::string detail = "登录票据已持久化，主界面已就绪";
    XftTextExtentsUtf8(app.display, app.bodyFont,
                       reinterpret_cast<const FcChar8 *>(detail.c_str()),
                       static_cast<int>(detail.size()), &extents);
    drawText(app, app.bodyFont, app.mutedColor,
             centerX - extents.xOff / 2, panelY + 324, detail);

    fillRoundedRect(app, centerX - 92, panelY + 354, 184, 38, 19, 0x213140);
    const std::string badge = "安全会话已建立";
    XftTextExtentsUtf8(app.display, app.bodyFont,
                       reinterpret_cast<const FcChar8 *>(badge.c_str()),
                       static_cast<int>(badge.size()), &extents);
    drawText(app, app.bodyFont, app.successColor,
             centerX - extents.xOff / 2, panelY + 378, badge);

    drawText(app, app.bodyFont, app.mutedColor,
             panelX + 28, panelY + panelHeight - 28,
             "联系人、会话和消息同步将在协议层接入后显示在这里");
    XFlush(app.display);
}

void render(App &app)
{
    if (app.page == Page::Main) {
        renderMain(app);
    } else {
        renderLogin(app);
    }
}

void setWindowTitle(App &app, const std::string &title)
{
    XStoreName(app.display, app.window, title.c_str());
    XChangeProperty(app.display, app.window,
                    XInternAtom(app.display, "_NET_WM_NAME", False),
                    XInternAtom(app.display, "UTF8_STRING", False),
                    8, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(title.c_str()),
                    static_cast<int>(title.size()));
}

void showMainPage(App &app, const std::string &loginPayload)
{
    constexpr std::string_view prefix = "uin=";
    if (loginPayload.rfind(prefix, 0) == 0) {
        const std::size_t end = loginPayload.find('\t', prefix.size());
        app.accountUin = loginPayload.substr(prefix.size(), end - prefix.size());
    }
    constexpr std::string_view devicePrefix = "\tdevice=";
    const std::size_t device = loginPayload.find(devicePrefix);
    if (device != std::string::npos) {
        app.deviceName = loginPayload.substr(device + devicePrefix.size());
    }
    app.page = Page::Main;
    if (app.qrImage) {
        app.qrImage->data = nullptr;
        XDestroyImage(app.qrImage);
        app.qrImage = nullptr;
    }
    const int screen = DefaultScreen(app.display);
    const int x = std::max(0, (DisplayWidth(app.display, screen) - kMainWidth) / 2);
    const int y = std::max(0, (DisplayHeight(app.display, screen) - kMainHeight) / 2);
    XMoveResizeWindow(app.display, app.window, x, y, kMainWidth, kMainHeight);
    setWindowTitle(app, "QQ");
    render(app);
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
                                     0, 0, kLoginWidth, kLoginHeight, 0,
                                     BlackPixel(app.display, screen),
                                     rgb(kBackground));
    setWindowTitle(app, "QQ 客户端登录");

    XClassHint classHint{};
    classHint.res_name = const_cast<char *>("qq");
    classHint.res_class = const_cast<char *>("QQ");
    XSetClassHint(app.display, app.window, &classHint);

    constexpr int iconSide = 64;
    std::vector<unsigned long> icon(2 + iconSide * iconSide, 0);
    icon[0] = iconSide;
    icon[1] = iconSide;
    for (int y = 4; y < 60; ++y) {
        for (int x = 4; x < 60; ++x) {
            const int cornerX = std::min(x - 4, 59 - x);
            const int cornerY = std::min(y - 4, 59 - y);
            if (cornerX < 12 && cornerY < 12
                && (12 - cornerX) * (12 - cornerX) + (12 - cornerY) * (12 - cornerY) > 144) {
                continue;
            }
            icon[2 + y * iconSide + x] = 0xff2aabeeUL;
        }
    }
    auto strokeCircle = [&](int centerX, int centerY, int radius) {
        for (int y = centerY - radius - 4; y <= centerY + radius + 4; ++y) {
            for (int x = centerX - radius - 4; x <= centerX + radius + 4; ++x) {
                const int dx = x - centerX;
                const int dy = y - centerY;
                const int distance = dx * dx + dy * dy;
                if (x >= 0 && x < iconSide && y >= 0 && y < iconSide
                    && distance >= (radius - 2) * (radius - 2)
                    && distance <= (radius + 2) * (radius + 2)) {
                    icon[2 + y * iconSide + x] = 0xffffffffUL;
                }
            }
        }
    };
    strokeCircle(23, 26, 10);
    strokeCircle(41, 37, 10);
    for (int i = 0; i < 9; ++i) {
        icon[2 + (49 + i) * iconSide + (49 + i)] = 0xffffffffUL;
        icon[2 + (49 + i) * iconSide + (50 + i)] = 0xffffffffUL;
    }
    XChangeProperty(app.display, app.window,
                    XInternAtom(app.display, "_NET_WM_ICON", False),
                    XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<unsigned char *>(icon.data()),
                    static_cast<int>(icon.size()));
    XSelectInput(app.display, app.window,
                 ExposureMask | ButtonPressMask | KeyPressMask | StructureNotifyMask);
    app.gc = XCreateGC(app.display, app.window, 0, nullptr);
    app.textDraw = XftDrawCreate(app.display, app.window, app.visual, app.colormap);
    app.titleFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=18:weight=bold");
    app.bodyFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=11");
    app.heroFont = XftFontOpenName(app.display, screen, "Noto Sans CJK SC:size=28:weight=bold");
    if (!app.titleFont) {
        app.titleFont = XftFontOpenName(app.display, screen, "sans:size=18:weight=bold");
    }
    if (!app.bodyFont) {
        app.bodyFont = XftFontOpenName(app.display, screen, "sans:size=11");
    }
    if (!app.heroFont) {
        app.heroFont = XftFontOpenName(app.display, screen, "sans:size=28:weight=bold");
    }
    XftColorAllocName(app.display, app.visual, app.colormap, "#f5f5f5", &app.textColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#aeb9c4", &app.mutedColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#ffffff", &app.buttonColor);
    XftColorAllocName(app.display, app.visual, app.colormap, "#4dcd5e", &app.successColor);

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

    App app;
    if (!initX11(app)) return 1;
    std::fprintf(stderr, "安全签名: %s\n",
                 qq::security::signingAvailable() ? "使用本机官方模块"
                                                  : "未启用（扫码授权将被服务器拒绝）");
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
    app.api.onLogin = [&app](const std::string &payload) {
        app.status = "QQ 客户端登录成功，已获取登录票据";
        showMainPage(app, payload);
    };
    app.api.start();
    render(app);

    int x11Fd = ConnectionNumber(app.display);
    int eventFd = app.api.eventFd();
    bool running = true;
    while (running) {
        pollfd fds[2] = {
            {x11Fd, POLLIN, 0},
            {eventFd, POLLIN, 0},
        };
        if (::poll(fds, 2, -1) < 0) break;
        if (eventFd >= 0 && (fds[1].revents & POLLIN)) app.api.readEvents();
        while (XPending(app.display)) {
            XEvent event;
            XNextEvent(app.display, &event);
            if (event.type == Expose && event.xexpose.count == 0) {
                render(app);
            } else if (event.type == ButtonPress && app.page == Page::Login) {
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
    return 0;
}
