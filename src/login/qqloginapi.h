#pragma once

#include <cstdint>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace qq::wtlogin {
class Session;
}

class QqLoginApi
{
public:
    enum class State
    {
        Starting,
        WaitingForScan,
        WaitingForConfirm,
        Succeeded,
        Cancelled,
        Failed,
    };

    using QrCallback = std::function<void(std::vector<std::uint8_t>, const std::string &)>;
    using StateCallback = std::function<void(State, const std::string &)>;
    using LoginCallback = std::function<void(const std::string &)>;

    QqLoginApi();
    ~QqLoginApi();

    bool start();
    void refresh();
    void cancel();
    void shutdown();
    void readEvents();
    int eventFd() const;

    QrCallback onQrCode;
    StateCallback onState;
    LoginCallback onLogin;

private:
    void workerLoop();
    void emitEvent(const std::string &event);
    void emitState(const std::string &message);
    void emitFatal(const std::string &message);
    void saveSession();
    void setState(State state, const std::string &message);
    void fail(const std::string &message);

    int eventWriteFd_ = -1;
    int eventReadFd_ = -1;
    std::string inputBuffer_;
    State state_ = State::Starting;
    std::thread worker_;
    std::atomic_bool stopRequested_{false};
    std::atomic_bool restartRequested_{false};
    std::atomic_bool cancelRequested_{false};
    std::unique_ptr<qq::wtlogin::Session> session_;
};
