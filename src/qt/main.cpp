// Qt6 cross-platform shell: QR login + status.
// The X11 client stays the reference implementation; this target exists so the
// same core (protocol/login/security) can ship on Windows.

#include <QApplication>
#include <QImage>
#include <QLabel>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <deque>
#include <mutex>

#include "login/qqloginapi.h"

namespace {

struct UiEvent
{
    enum class Kind { Qr, Status, Failed } kind = Kind::Status;
    std::string text;
    QImage image;
};

class LoginWindow : public QWidget
{
public:
    LoginWindow()
    {
        setWindowTitle(QStringLiteral("QQ"));
        resize(520, 640);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(24, 24, 24, 24);
        layout->setSpacing(16);
        qr_ = new QLabel(this);
        qr_->setAlignment(Qt::AlignCenter);
        qr_->setMinimumSize(340, 340);
        qr_->setText(QStringLiteral("正在获取二维码…"));
        status_ = new QLabel(this);
        status_->setWordWrap(true);
        auto *refresh = new QPushButton(QStringLiteral("刷新二维码"), this);
        layout->addWidget(qr_, 1);
        layout->addWidget(status_);
        layout->addWidget(refresh);

        connect(refresh, &QPushButton::clicked, this, [this] { api_.refresh(); });

        api_.onQrCode = [this](std::vector<std::uint8_t> bytes, const std::string &) {
            UiEvent event;
            event.kind = UiEvent::Kind::Qr;
            event.image = QImage::fromData(bytes.data(), static_cast<int>(bytes.size()), "PNG");
            push(std::move(event));
        };
        api_.onState = [this](QqLoginApi::State, const std::string &message) {
            UiEvent event;
            event.kind = UiEvent::Kind::Status;
            event.text = message;
            push(std::move(event));
        };
        api_.onLogin = [this](const std::string &) {
            UiEvent event;
            event.kind = UiEvent::Kind::Status;
            event.text = "登录成功，会话已建立";
            push(std::move(event));
        };
        api_.start();

        timer_.setInterval(40);
        connect(&timer_, &QTimer::timeout, this, &LoginWindow::drain);
        timer_.start();
    }

    ~LoginWindow() override
    {
        timer_.stop();
        api_.shutdown();
    }

private:
    void push(UiEvent event)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_back(std::move(event));
    }

    void drain()
    {
        std::deque<UiEvent> pending;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending.swap(queue_);
        }
        for (auto &event : pending) {
            if (event.kind == UiEvent::Kind::Qr) {
                if (event.image.isNull()) continue;
                qr_->setPixmap(QPixmap::fromImage(event.image).scaled(
                    320, 320, Qt::KeepAspectRatio, Qt::SmoothTransformation));
            } else {
                status_->setText(QString::fromStdString(event.text));
            }
        }
    }

    QqLoginApi api_;
    QLabel *qr_ = nullptr;
    QLabel *status_ = nullptr;
    QTimer timer_;
    std::mutex mutex_;
    std::deque<UiEvent> queue_;
};

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    LoginWindow window;
    window.show();
    return app.exec();
}
