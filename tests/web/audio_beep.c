/* Guest audio test: opens /dev/dsp (OSS), configures 48000 Hz stereo S16LE,
 * plays a 0.35s 440Hz+660Hz chime with smooth envelope, and drains. */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SNDCTL_DSP_SYNC     0x00005001u
#define SNDCTL_DSP_SPEED    0xC0045002u
#define SNDCTL_DSP_SETFMT   0xC0045005u
#define SNDCTL_DSP_CHANNELS 0xC0045006u
#define AFMT_S16_LE         0x00000010

int main(void) {
    int fd = open("/dev/dsp", O_WRONLY);
    if (fd < 0) {
        fprintf(stderr, "audio_beep: open /dev/dsp failed: %s\n", strerror(errno));
        return 1;
    }
    int fmt = AFMT_S16_LE, ch = 2, rate = 48000;
    if (ioctl(fd, SNDCTL_DSP_SETFMT, &fmt) < 0 ||
        ioctl(fd, SNDCTL_DSP_CHANNELS, &ch) < 0 ||
        ioctl(fd, SNDCTL_DSP_SPEED, &rate) < 0) {
        fprintf(stderr, "audio_beep: ioctl failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    const int frames = (rate * 35) / 100; // 0.35 seconds
    int16_t buf[1024 * 2];
    size_t total_bytes = 0;
    int pos = 0;
    while (pos < frames) {
        int n = frames - pos;
        if (n > 1024) n = 1024;
        for (int i = 0; i < n; ++i) {
            double t = (double)(pos + i) / (double)rate;
            double env = 1.0;
            if (t < 0.02) env = t / 0.02;
            else if (t > 0.30) env = (0.35 - t) / 0.05;
            if (env < 0.0) env = 0.0;
            double s = 0.22 * env * (sin(2.0 * 3.141592653589793 * 440.0 * t) +
                                     0.5 * sin(2.0 * 3.141592653589793 * 660.0 * t));
            int16_t v = (int16_t)(s * 32767.0);
            buf[i * 2] = v;
            buf[i * 2 + 1] = v;
        }
        size_t chunk = (size_t)n * 4;
        ssize_t wr = write(fd, buf, chunk);
        if (wr < 0) {
            fprintf(stderr, "audio_beep: write failed: %s\n", strerror(errno));
            close(fd);
            return 1;
        }
        total_bytes += (size_t)wr;
        pos += n;
    }
    ioctl(fd, SNDCTL_DSP_SYNC, 0);
    close(fd);
    printf("audio_beep: played %d frames (%zu bytes) at %dHz %dch S16LE to /dev/dsp\n",
           frames, total_bytes, rate, ch);
    return 0;
}
