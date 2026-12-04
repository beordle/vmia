#ifndef VMIA_MAC_AUDIO_H
#define VMIA_MAC_AUDIO_H

typedef struct MacAudio MacAudio;

#define MAC_AUDIO_CONTROL_DIRECTORY "audio"

int mac_audio_command(int argc, char *const argv[]);
MacAudio *mac_audio_start(const char *directory, const char *control_directory);
void mac_audio_stop(MacAudio *audio);

#endif
