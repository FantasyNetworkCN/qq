#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace qq {

class TcpSocket
{
public:
    TcpSocket() = default;
    ~TcpSocket();

    TcpSocket(const TcpSocket &) = delete;
    TcpSocket &operator=(const TcpSocket &) = delete;

    bool connect(const std::string &host, std::uint16_t port, int timeoutMs = 15000);
    void close();
    bool isOpen() const;
    int nativeHandle() const;
    bool waitReadable(int timeoutMs);
    bool writeAll(const std::vector<std::uint8_t> &data);
    bool readExact(std::vector<std::uint8_t> &data, std::size_t size);

private:
    int fd_ = -1;
};

} // namespace qq
