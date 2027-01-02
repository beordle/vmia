#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <errno.h>
#include <jni.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

JNIEXPORT jint JNICALL Java_com_vmia_ios_MainActivity_nativeAhbOpenServer(
    JNIEnv *env, jclass cls, jstring jpath) {
    (void)cls;
    if (!jpath) return -1;
    const char *path = (*env)->GetStringUTFChars(env, jpath, NULL);
    if (!path) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        (*env)->ReleaseStringUTFChars(env, jpath, path);
        return -1;
    }
    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sun.sun_path)) {
        close(fd);
        (*env)->ReleaseStringUTFChars(env, jpath, path);
        return -1;
    }
    strcpy(sun.sun_path, path);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0 || listen(fd, 4) != 0) {
        close(fd);
        (*env)->ReleaseStringUTFChars(env, jpath, path);
        return -1;
    }
    (*env)->ReleaseStringUTFChars(env, jpath, path);
    return fd;
}

JNIEXPORT jint JNICALL Java_com_vmia_ios_MainActivity_nativeAhbAccept(
    JNIEnv *env, jclass cls, jint serverFd, jobjectArray outBufs) {
    (void)cls;
    if (serverFd < 0 || !outBufs) return -1;
    int client = accept(serverFd, NULL, NULL);
    if (client < 0) return -1;
    for (int i = 0; i < 2; ++i) {
        AHardwareBuffer *ahb = NULL;
        if (AHardwareBuffer_recvHandleFromUnixSocket(client, &ahb) != 0 || !ahb) {
            close(client);
            return -1;
        }
        jobject jhb = AHardwareBuffer_toHardwareBuffer(env, ahb);
        AHardwareBuffer_release(ahb);
        if (!jhb) {
            close(client);
            return -1;
        }
        (*env)->SetObjectArrayElement(env, outBufs, i, jhb);
        (*env)->DeleteLocalRef(env, jhb);
    }
    return client;
}

JNIEXPORT jint JNICALL Java_com_vmia_ios_MainActivity_nativeAhbWaitSlot(
    JNIEnv *env, jclass cls, jint clientFd) {
    (void)env;
    (void)cls;
    if (clientFd < 0) return -1;
    uint32_t slot = 0;
    uint8_t *p = (uint8_t *)&slot;
    size_t got = 0;
    while (got < sizeof(slot)) {
        ssize_t n = recv(clientFd, p + got, sizeof(slot) - got, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    // Drain any already-queued newer frame notifications so we always present the latest
    // slot instead of wasting SurfaceFlinger/composer cycles on superseded frames.
    uint32_t buf[16];
    for (;;) {
        ssize_t n = recv(clientFd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n <= 0) break;
        size_t full = (size_t)n / sizeof(uint32_t);
        size_t rem = (size_t)n % sizeof(uint32_t);
        if (full > 0) slot = buf[full - 1];
        if (rem > 0) {
            uint8_t tail[sizeof(uint32_t)];
            memcpy(tail, (const uint8_t *)buf + full * sizeof(uint32_t), rem);
            size_t tgot = rem;
            while (tgot < sizeof(tail)) {
                ssize_t r = recv(clientFd, tail + tgot, sizeof(tail) - tgot, 0);
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) return -1;
                tgot += (size_t)r;
            }
            memcpy(&slot, tail, sizeof(slot));
        }
        if ((size_t)n < sizeof(buf)) break;
    }
    return (jint)(slot & 1u);
}

JNIEXPORT void JNICALL Java_com_vmia_ios_MainActivity_nativeAhbClose(
    JNIEnv *env, jclass cls, jint fd) {
    (void)env;
    (void)cls;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
}
