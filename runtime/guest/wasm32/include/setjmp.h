#ifndef _VMIA_SETJMP_H
#define _VMIA_SETJMP_H

#ifdef __cplusplus
extern "C" {
#endif

typedef int jmp_buf[16];

static inline int setjmp(jmp_buf env) { (void)env; return 0; }
void longjmp(jmp_buf env, int val) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif

#endif
