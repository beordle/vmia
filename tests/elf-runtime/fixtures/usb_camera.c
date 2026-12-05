// A real guest process, built for each target with Linux uapi headers.
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <time.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#ifdef VMIA_TEST_LIBUDEV
#include <libudev.h>
#endif

_Static_assert(sizeof(struct v4l2_format) == 208, "the 64-bit Linux V4L2 ABI");

static void require(int condition, const char *message) {
    if (condition) return;
    fprintf(stderr, "%s (errno=%d)\n", message, errno);
    exit(1);
}

static void say(const char *line) {
    puts(line);
    fflush(stdout);
}

static uint64_t recv_event(int monitor, const char *action) {
    char bytes[512];
    struct sockaddr_nl sender = {0};
    socklen_t size = sizeof(sender);
    ssize_t length = recvfrom(monitor, bytes, sizeof(bytes), MSG_DONTWAIT,
                              (struct sockaddr *)&sender, &size);
    require(length > 0 && bytes[length - 1] == '\0', "read a NUL-separated camera uevent");
    require(sender.nl_family == AF_NETLINK && sender.nl_pid == 0 && sender.nl_groups == 1,
            "kernel multicast source");
    char check[48];
    snprintf(check, sizeof(check), "ACTION=%s", action);
    int correct = 0, name = 0, subsystem = 0;
    uint64_t sequence = 0;
    for (char *at = bytes; at < bytes + length; at += strlen(at) + 1) {
        correct |= !strcmp(at, check);
        name |= !strcmp(at, "DEVNAME=video0");
        subsystem |= !strcmp(at, "SUBSYSTEM=video4linux");
        if (!strncmp(at, "SEQNUM=", 7)) sequence = strtoull(at + 7, NULL, 10);
    }
    require(correct && name && subsystem && sequence, "camera uevent contents");
    return sequence;
}

static int wait_event(int monitor, int timeout) {
    struct pollfd signal = {.fd = monitor, .events = POLLIN};
    while (timeout > 0) {
        int slice = timeout < 250 ? timeout : 250;
        int n;
        do { n = poll(&signal, 1, slice); } while (n < 0 && errno == EINTR);
        require(n >= 0 && (!n || signal.revents & POLLIN), "poll the hotplug monitor");
        if (n) return n;
        timeout -= slice;
    }
    return 0;
}

#ifdef VMIA_TEST_LIBUDEV
static void udev_event(struct udev_monitor *monitor, const char *action) {
    require(wait_event(udev_monitor_get_fd(monitor), 1000), "libudev monitor received hotplug");
    struct udev_device *device = udev_monitor_receive_device(monitor);
    require(device && udev_device_get_action(device) && udev_device_get_devnode(device) &&
            !strcmp(udev_device_get_action(device), action) &&
            !strcmp(udev_device_get_devnode(device), "/dev/video0"), "libudev sees a camera device");
    udev_device_unref(device);
}
#endif

static void check_absent(int old) {
    struct stat st;
    errno = 0;
    require(stat("/dev/video0", &st) == -1 && errno == ENOENT, "devfs node absent");
    require(stat("/sys/devices/virtual/video4linux/video0", &st) == -1 && errno == ENOENT,
            "camera sysfs device absent");
    if (old < 0) return;
    unsigned char value;
    errno = 0;
    require(read(old, &value, sizeof(value)) == -1 && errno == ENODEV, "old camera descriptor is dead");
    struct v4l2_capability caps;
    require(ioctl(old, VIDIOC_QUERYCAP, &caps) == -1 && errno == ENODEV, "old camera ioctl is dead");
    struct pollfd status = {.fd = old, .events = POLLIN};
    require(poll(&status, 1, 0) == 1 && (status.revents & (POLLERR | POLLHUP)) == (POLLERR | POLLHUP),
            "old camera wakes poll with hangup");
}

static int frames(void) {
    struct stat st;
    require(!stat("/dev/video0", &st) && S_ISCHR(st.st_mode) && major(st.st_rdev) == 81 && !minor(st.st_rdev),
            "devfs publishes a V4L2 character device");
    int attribute = open("/sys/class/video4linux/video0/dev", O_RDONLY);
    char dev[16] = {0};
    require(attribute >= 0 && read(attribute, dev, sizeof(dev)) == 5 && !strcmp(dev, "81:0\n"),
            "sysfs class entry resolves to the camera's device number");
    close(attribute);
    int video = open("/dev/video0", O_RDWR | O_NONBLOCK);
    require(video >= 0, "open video0");
    struct v4l2_capability caps = {0};
    require(!ioctl(video, VIDIOC_QUERYCAP, &caps) &&
            (caps.device_caps & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_READWRITE)) ==
                (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_READWRITE), "V4L2 capture capabilities");
    struct v4l2_fmtdesc fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    require(!ioctl(video, VIDIOC_ENUM_FMT, &fmt) && fmt.pixelformat == V4L2_PIX_FMT_YUYV, "V4L2 enumerate format");
    struct v4l2_format format = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    require(!ioctl(video, VIDIOC_G_FMT, &format) && format.fmt.pix.pixelformat == V4L2_PIX_FMT_YUYV &&
            format.fmt.pix.sizeimage == 64 * 48 * 2, "V4L2 capture format");
    unsigned char first[64 * 48 * 2], next[64 * 48 * 2];
    struct pollfd status = {.fd = video, .events = POLLIN};
    require(poll(&status, 1, 1000) == 1 && (status.revents & POLLIN), "capture readiness");
    require(read(video, first, sizeof(first)) == sizeof(first) && read(video, next, sizeof(next)) == sizeof(next) &&
            first[1] == 128 && next[1] == 128 && memcmp(first, next, sizeof(first)), "two distinct complete frames");
    return video;
}

int main(void) {
    const uint64_t continuation = (uint64_t)(uintptr_t)&continuation;
    check_absent(-1);
    int monitor = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_groups = 1};
    require(monitor >= 0 && !bind(monitor, (struct sockaddr *)&addr, sizeof(addr)), "subscribe to kernel uevents");
#ifdef VMIA_TEST_LIBUDEV
    struct udev *udev = udev_new();
    struct udev_monitor *udev_monitor = udev_monitor_new_from_netlink(udev, "kernel");
    require(udev_monitor && !udev_monitor_enable_receiving(udev_monitor), "start libudev's kernel monitor");
#endif
    say("camera: ready absent");
    require(wait_event(monitor, 15000), "first plug event");
    uint64_t added = recv_event(monitor, "add");
#ifdef VMIA_TEST_LIBUDEV
    udev_event(udev_monitor, "add");
    struct udev_device *entry = udev_device_new_from_syspath(udev, "/sys/class/video4linux/video0");
    require(entry && udev_device_get_devnum(entry) == makedev(81, 0), "enumerate the camera with libudev");
    udev_device_unref(entry);
    say("camera: libudev received add and found video0");
#endif
    int old = frames();
    say("camera: initial frames");
    require(wait_event(monitor, 15000), "unplug event");
    require(recv_event(monitor, "remove") > added, "the remove follows the add");
#ifdef VMIA_TEST_LIBUDEV
    udev_event(udev_monitor, "remove");
    say("camera: libudev received remove");
#endif
    check_absent(old);
    say("camera: unplugged, old fd invalid");
    for (;;) {
        if (wait_event(monitor, 300)) break;
        check_absent(old);
        require(continuation == (uint64_t)(uintptr_t)&continuation, "recorded guest address still matches");
        say("camera: guest continues without video0");
    }
    require(recv_event(monitor, "add"), "replacement plug");
#ifdef VMIA_TEST_LIBUDEV
    udev_event(udev_monitor, "add");
    udev_monitor_unref(udev_monitor);
    udev_unref(udev);
#endif
    int replacement = frames();
    unsigned char byte;
    require(old != replacement && read(old, &byte, sizeof(byte)) == -1 && errno == ENODEV,
            "reattachment does not revive the old descriptor");
    say("camera: replug produces frames, old fd stays invalid");
    close(replacement);
    close(old);
    close(monitor);
    return 0;
}
