#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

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

    static int runNodeMain();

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
    void send(const std::string &json);
    void setState(State state, const std::string &message);
    void fail(const std::string &message);

    int commandWriteFd_ = -1;
    int eventReadFd_ = -1;
    std::string inputBuffer_;
    State state_ = State::Starting;
    bool ready_ = false;
    bool qrPending_ = false;
    bool cancelled_ = false;
};
