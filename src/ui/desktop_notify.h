#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct DBusConnection;

namespace qq::ui {

struct NotificationImage
{
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;
};

class DesktopNotifier
{
public:
    DesktopNotifier() = default;
    ~DesktopNotifier();
    DesktopNotifier(const DesktopNotifier &) = delete;
    DesktopNotifier &operator=(const DesktopNotifier &) = delete;

    void notify(const std::string &title, const std::string &body,
                std::uint32_t replacesId,
                const NotificationImage *image = nullptr);
    void shutdown();

private:
    bool connect();

    DBusConnection *connection_ = nullptr;
    bool attempted_ = false;
};

} // namespace qq::ui
