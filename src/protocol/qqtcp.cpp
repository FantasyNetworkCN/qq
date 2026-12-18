#include "qqtcp.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace qq {

TcpSocket::~TcpSocket()
{
    close();
}

bool TcpSocket::connect(const std::string &host, std::uint16_t port, int timeoutMs)
{
    close();
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    addrinfo *addresses = nullptr;
    const std::string service = std::to_string(port);
    if (getaddrinfo(host.c_str(), service.c_str(), &hints, &addresses) != 0) {
        return false;
    }

    for (addrinfo *address = addresses; address; address = address->ai_next) {
        int fd = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd < 0) continue;
        const int flags = ::fcntl(fd, F_GETFL, 0);
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        const int result = ::connect(fd, address->ai_addr, address->ai_addrlen);
        if (result != 0 && errno != EINPROGRESS) {
            ::close(fd);
            continue;
        }

        pollfd descriptor{fd, POLLOUT, 0};
        if (::poll(&descriptor, 1, timeoutMs) <= 0) {
            ::close(fd);
            continue;
        }
        int error = 0;
        socklen_t length = sizeof(error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error != 0) {
            ::close(fd);
            continue;
        }
        ::fcntl(fd, F_SETFL, flags);
        timeval timeout{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        fd_ = fd;
        break;
    }
    freeaddrinfo(addresses);
    return fd_ >= 0;
}

void TcpSocket::close()
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool TcpSocket::isOpen() const
{
    return fd_ >= 0;
}

int TcpSocket::nativeHandle() const
{
    return fd_;
}

bool TcpSocket::waitReadable(int timeoutMs)
{
    if (fd_ < 0) return false;
    pollfd descriptor{fd_, POLLIN, 0};
    int result;
    do {
        result = ::poll(&descriptor, 1, timeoutMs);
    } while (result < 0 && errno == EINTR);
    return result > 0 && (descriptor.revents & (POLLIN | POLLHUP | POLLERR));
}

bool TcpSocket::writeAll(const std::vector<std::uint8_t> &data)
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t count =
            ::send(fd_, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (count <= 0) {
            if (count < 0 && errno == EINTR) continue;
            close();
            return false;
        }
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

bool TcpSocket::readExact(std::vector<std::uint8_t> &data, std::size_t size)
{
    data.resize(size);
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t count = ::recv(fd_, data.data() + offset, size - offset, 0);
        if (count <= 0) {
            if (count < 0 && errno == EINTR) continue;
            close();
            return false;
        }
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

} // namespace qq
