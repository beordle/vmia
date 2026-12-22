#ifndef _VMIA_ERR_H
#define _VMIA_ERR_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

void err(int eval, const char *fmt, ...) __attribute__((noreturn));
void errx(int eval, const char *fmt, ...) __attribute__((noreturn));
void warn(const char *fmt, ...);
void warnx(const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif
