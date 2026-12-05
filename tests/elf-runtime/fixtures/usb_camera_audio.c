// Run the existing camera probe alongside a persistent PCM playback/capture client.
// Link with usb_camera.c compiled with -Dmain=camera_main.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define AUDIO_DIR "/tmp/.vmia-audio"

static atomic_bool finished;
static int input, output;

extern int camera_main(void);

static void require(int ok, const char *name) {
    if (ok) return;
    perror(name);
    exit(1);
}

static void *duplex(void *unused) {
    (void)unused;
    int16_t playback[960], capture[480];
    for (size_t i = 0; i < sizeof(playback) / sizeof(*playback); i += 2)
        playback[i] = playback[i + 1] = i % 100 < 50 ? 300 : -300;
    int played = 0, captured = 0, peak = 0;
    unsigned periods = 0;
    do {
        ssize_t size = write(output, playback, sizeof(playback));
        require(size >= 0 || errno == EAGAIN, "write playback PCM");
        if (size > 0) played += (int)size;
        size = read(input, capture, sizeof(capture));
        require(size >= 0 || errno == EAGAIN, "read captured PCM");
        if (size > 0) {
            captured += (int)size;
            for (size_t i = 0; i < (size_t)size / sizeof(*capture); ++i) {
                int signal = abs(capture[i]);
                if (signal > peak) peak = signal;
            }
        }
        if (++periods % 25 == 0) {
            printf("audio: duplex played=%d captured=%d peak=%d\n", played, captured, peak);
            fflush(stdout);
            peak = 0;
        }
        nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
    } while (!atomic_load(&finished));
    return NULL;
}

int main(void) {
    require(mkdir(AUDIO_DIR, 0700) == 0, "create audio directory");
    require(mkfifo(AUDIO_DIR "/output", 0600) == 0, "create playback FIFO");
    require(mkfifo(AUDIO_DIR "/input", 0600) == 0, "create capture FIFO");
    input = open(AUDIO_DIR "/input", O_RDWR | O_NONBLOCK);
    output = open(AUDIO_DIR "/output", O_RDWR | O_NONBLOCK);
    require(input >= 0 && output >= 0, "open PCM FIFOs");
    int marker = open(AUDIO_DIR "/recording", O_CREAT | O_WRONLY, 0600);
    require(marker >= 0, "request microphone capture");
    close(marker);
    pthread_t thread;
    require(pthread_create(&thread, NULL, duplex, NULL) == 0, "start PCM client");
    int status = camera_main();
    nanosleep(&(struct timespec){.tv_sec = 1}, NULL);
    atomic_store(&finished, 1);
    require(pthread_join(thread, NULL) == 0, "join PCM client");
    unlink(AUDIO_DIR "/recording");
    close(input);
    close(output);
    return status;
}
