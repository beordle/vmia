#include <QApplication>
#include <QImage>
#include <QLabel>
#include <QPixmap>
#include <QPushButton>
#include <QSocketNotifier>
#include <QTimer>
#include <QVBoxLayout>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <libudev.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static void require(bool condition, const char *message) {
    if (condition) return;
    std::fprintf(stderr, "camera: %s (errno=%d)\n", message, errno);
    std::exit(1);
}

static void say(const char *message) {
    std::puts(message);
    std::fflush(stdout);
}

static int capture(QLabel &preview) {
    int fd = open("/dev/video0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    require(fd >= 0, "open /dev/video0");
    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    require(!ioctl(fd, VIDIOC_G_FMT, &format) && format.fmt.pix.pixelformat == V4L2_PIX_FMT_YUYV &&
            format.fmt.pix.width == 64 && format.fmt.pix.height == 48, "get simulated V4L2 format");
    std::array<unsigned char, 64 * 48 * 2> first{}, next{};
    require(read(fd, first.data(), first.size()) == ssize_t(first.size()) &&
            read(fd, next.data(), next.size()) == ssize_t(next.size()) &&
            first != next, "read two distinct camera frames");
    QImage image(64, 48, QImage::Format_Grayscale8);
    for (int y = 0; y < image.height(); ++y) {
        auto *row = image.scanLine(y);
        for (int x = 0; x < image.width(); ++x) row[x] = next[(y * 64 + x) * 2];
    }
    preview.setPixmap(QPixmap::fromImage(image.scaled(320, 240)));
    return fd;
}

static void require_detached(int fd) {
    unsigned char byte;
    errno = 0;
    require(read(fd, &byte, sizeof(byte)) < 0 && errno == ENODEV, "old video descriptor returns ENODEV");
}

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QString name = argc >= 2 ? QString::fromUtf8(argv[1]) : QStringLiteral("VMIA camera");
    const bool test_input = argc == 3 && !std::strcmp(argv[2], "--test-input");
    struct stat status{};
    require(!stat("/run/udev/control", &status) && S_ISSOCK(status.st_mode), "eudevd control socket");
    require(stat("/dev/video0", &status) < 0 && errno == ENOENT, "camera starts disconnected");
    udev *context = udev_new();
    require(context, "create libudev context");
    udev_monitor *monitor = udev_monitor_new_from_netlink(context, "udev");
    require(monitor && !udev_monitor_filter_add_match_subsystem_devtype(monitor, "video4linux", nullptr) &&
            !udev_monitor_enable_receiving(monitor), "subscribe to the userspace udev channel");

    QWidget window;
    QVBoxLayout layout(&window);
    QLabel preview("Waiting for camera");
    QPushButton input("Click to increment");
    layout.addWidget(&preview, 1);
    layout.addWidget(&input);
    preview.setAlignment(Qt::AlignCenter);
    window.setWindowTitle(name + " waiting");
    window.resize(420, 300);
    window.show();
    int clicks = 0;
    QObject::connect(&input, &QPushButton::clicked, &app, [&] {
        input.setText(QStringLiteral("Clicks: %1").arg(++clicks));
        std::printf("camera: click count %d\n", clicks);
        std::fflush(stdout);
    });
    int previous = -1, current = -1, events = 0;
    unsigned long long sequence = 0;
    QSocketNotifier notifier(udev_monitor_get_fd(monitor), QSocketNotifier::Read);
    QObject::connect(&notifier, &QSocketNotifier::activated, &app, [&] {
        udev_device *device = udev_monitor_receive_device(monitor);
        require(device, "receive a processed libudev event");
        const char *action = udev_device_get_action(device);
        const char *node = udev_device_get_devnode(device);
        unsigned long long next = udev_device_get_seqnum(device);
        require(action && node && !std::strcmp(node, "/dev/video0") && next > sequence,
                "receive ordered events for /dev/video0");
        sequence = next;
        if (!std::strcmp(action, "add")) {
            require(events == 0 || events == 2, "add after detach");
            require(udev_device_get_is_initialized(device), "receive eudev-initialized camera");
            require(!stat("/run/udev/data/c81:0", &status), "read eudev camera database entry");
            const char *capabilities = udev_device_get_property_value(device, "ID_V4L_CAPABILITIES");
            require(capabilities && std::strstr(capabilities, ":capture:"), "read eudev's v4l_id property");
            current = capture(preview);
            window.setWindowTitle(name + (events ? " replugged" : " streaming"));
            if (previous >= 0) require_detached(previous);
            say(events ? "camera: udev add, reopened and read frames, old fd stays invalid" :
                         "camera: udev add, read frames");
        } else {
            require(!std::strcmp(action, "remove") && events == 1, "remove after initial add");
            require(stat("/dev/video0", &status) < 0 && errno == ENOENT, "device node disappears");
            require_detached(current);
            previous = current;
            current = -1;
            preview.setText("Camera removed");
            window.setWindowTitle(name + " detached");
            say("camera: udev remove, old fd returns ENODEV");
        }
        ++events;
        udev_device_unref(device);
    });
    QTimer completion;
    QObject::connect(&completion, &QTimer::timeout, &app, [&] {
        if (test_input && !unlink("/root/.vmia-camera-probe-click")) input.click();
        if (events == 3 && !access("/root/.vmia-camera-probe-finish", F_OK)) app.quit();
    });
    completion.start(100);
    QTimer::singleShot(0, &app, [] { say("camera: udev monitor ready"); });
    QTimer::singleShot(60000, &app, [&] { app.exit(events == 3 ? 0 : 1); });
    int result = app.exec();
    if (current >= 0) close(current);
    if (previous >= 0) close(previous);
    udev_monitor_unref(monitor);
    udev_unref(context);
    return events == 3 ? result : 1;
}
