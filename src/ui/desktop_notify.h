#pragma once

#include <cstdint>
#include <string>

struct DBusConnection;

namespace qq::ui {

class DesktopNotifier
{
public:
    DesktopNotifier() = default;
    ~DesktopNotifier();
    DesktopNotifier(const DesktopNotifier &) = delete;
    DesktopNotifier &operator=(const DesktopNotifier &) = delete;

    void notify(const std::string &title, const std::string &body,
                std::uint32_t replacesId);
    void shutdown();

private:
    bool connect();

    DBusConnection *connection_ = nullptr;
    bool attempted_ = false;
};

} // namespace qq::ui
