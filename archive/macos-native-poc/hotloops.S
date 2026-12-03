#ifdef __APPLE__
#define CPU _bench_cpu
#define MEMORY _bench_memory
#else
#define CPU bench_cpu
#define MEMORY bench_memory
#endif

.text
.p2align 4
.globl CPU, MEMORY
CPU:
    b cpu_loop_start
MEMORY:
    b memory_loop_start
cpu_loop_start:
    mov x2, #6361
    mov x3, #1437
    mov x4, #42
1:
    madd x4, x4, x2, x3
    madd x4, x4, x2, x3
    madd x4, x4, x2, x3
    madd x4, x4, x2, x3
    subs x0, x0, #1
    b.ne 1b
    mov x0, x4
    ret
memory_loop_start:
    mov x2, #0
2:
    ldr x2, [x0, x2, lsl #3]
    subs x1, x1, #1
    b.ne 2b
    mov x0, x2
    ret
