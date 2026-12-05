#ifndef ELF_RUNTIME_DARWIN_INSTANCE_H
#define ELF_RUNTIME_DARWIN_INSTANCE_H

int instance_serve(const char *worker, const char *rootfs, const char *home, const char *control);
int instance_run(const char *control, char *const arguments[], int terminal);
int instance_run_session(const char *control, const char *snapshot, char *const arguments[], int saving, unsigned options,
                         const char *guest_env);
int instance_stop(const char *control);

#endif
