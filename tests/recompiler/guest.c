// The guest of tests/recompiler/run.sh: a freestanding x86-64 Linux program whose functions have
// loops, a jump table (vm), recursion (insert, walk), structures and byte, word and 64-bit memory
// accesses, a list relinked (relink), an argument only the function called through a pointer reads (handed_on). The second half of its rounds calls the same functions with other arguments.
typedef unsigned char u8;
typedef unsigned u32;
typedef unsigned long u64;
#define NI __attribute__((noinline))

static NI long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}

typedef struct Node {
    struct Node *l, *r;
    u32 key, hits;
} Node;

static u8 buf[65536], small[4096];
static u32 tab[256];
static Node pool[4096];
static u32 used;

NI u32 hash(const u8 *p, u64 n) {
    u32 h = 2166136261u;
    for (u64 i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

NI void fill(u8 *p, u64 n, u32 s) {
    for (u64 i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        p[i] = (u8)(s >> 24);
    }
}

NI void count(const u8 *p, u64 n) {
    for (u64 i = 0; i < n; i++) tab[p[i]]++;
}

static const u8 prog[] = {0, 0, 200, 1, 1, 3, 2, 2, 1, 3, 2, 0, 4, 1, 7, 5, 0, 255, 6, 0, 3, 7, 2, 0};

NI u32 vm(u32 seed) {
    u32 r[4] = {0, 0, seed, 0};
    u32 pc = 0;
    for (;;) {
        u8 a = prog[pc + 1] & 3, b = prog[pc + 2];
        switch (prog[pc]) {
        case 0: r[a] = b; break;
        case 1: r[a] += b; break;
        case 2: r[a] ^= r[b & 3]; break;
        case 3: r[a] *= 33; r[a] += r[b & 3]; break;
        case 4: r[a] = (r[a] << b) | (r[a] >> (32 - b)); break;
        case 5: r[a]--; break;
        case 6:
            if (r[a]) {
                pc = b;
                continue;
            }
            break;
        case 7: return r[a];
        }
        pc += 3;
    }
}

NI void bump(u32 *count) { *count += 1; }

NI Node *insert(Node *n, u32 k) {
    if (!n) {
        n = &pool[used++];
        n->l = n->r = 0;
        n->key = k;
        n->hits = 1;
        return n;
    }
    if (k == n->key) bump(&n->hits); // a field's address, handed on
    else if (k < n->key) n->l = insert(n->l, k);
    else n->r = insert(n->r, k);
    return n;
}

NI u32 walk(const Node *n) { return n ? walk(n->l) * 3 + n->key * n->hits + walk(n->r) : 1; }

// A callee that cannot return, which the compiler does not know: the work after the call is
// compiled, and nothing is known to reach it.
void stop(u32 code);
__asm__(".text\n.globl stop\nstop:\n push %rbp\n mov $231, %eax\n syscall\n ud2\n");

NI u32 guard(const u8 *p, u32 x) {
    u32 k[3] = {x, x >> 3, x >> 7};
    if (hash((const u8 *)k, sizeof k) == 0x12345678u) {
        stop(k[1] | 1024);
        k[2] += tab[p[0]];
    }
    return k[0] ^ k[2];
}

// Locals the compiler has to keep in the frame, of three sizes, that nobody else can see: held
// across a call, read back after it.
NI u32 mix(u32 a, u32 b) {
    volatile u32 x = a;
    volatile u64 y = b;
    volatile u8 z = (u8)a;
    for (u32 i = 0; i < 8; i++) {
        x = x * 31 + (u32)y;
        y = y ^ ((u64)x << 7) ^ walk(0);
        z = (u8)(z + x);
    }
    return x ^ (u32)(y >> 3) ^ z;
}

// A frame pointer that a callee is not known to keep (it does, by way of memory), read after the
// call: what is reached through it could be anywhere in the frame, which is then not known whole.
u32 lost(u32 x);
__asm__(".text\n.globl lost\nlost:\n push %rbp\n mov %rsp, %rbp\n sub $16, %rsp\n mov %edi, -4(%rbp)\n call hide\n"
        " mov -4(%rbp), %eax\n add $7, %eax\n add $16, %rsp\n pop %rbp\n ret\n"
        "hide:\n mov %rbp, hidden(%rip)\n xor %ebp, %ebp\n mov hidden(%rip), %rbp\n ret\n"
        ".bss\nhidden: .quad 0\n.text\n");

// Eight arguments: the last two go on the stack. And a call by address whose result is used.
NI u32 many(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u64 h) { return (a ^ b) + (c ^ d) + (e ^ f) + g * 3 + (u32)(h >> 5); }
static NI u32 twice(u32 x) { return x * 2 + 1; }
static NI u32 thrice(u32 x) { return x * 3 + 2; }
static u32 (*volatile const pick[2])(u32) = {twice, thrice};
NI u32 spread(u32 h, u32 s) {
    u32 r = many(h, s, h >> 3, s >> 5, h + s, h - s, h ^ 0x55, (u64)h << 9 | s);
    return r + pick[h & 1](s) + lost(r);
}

// What the front end leaves to its helpers (x87's arithmetic, a string comparison with explicit
// lengths, which reads RAX and RDX): what a helper says it touches of the state is tested at each
// call (rc_guest.c).
NI u32 real(u32 h, u32 s) {
    volatile long double a = (long double)(h & 0xfffff) + 0.5L, b = (long double)((s & 0xfff) | 1);
    long double q = a / b + a * b;
    u64 r = (u64)(long long)(q * 1024);
    u32 at;
    __asm__("movq %[x], %%xmm0\n movq %[y], %%xmm1\n pcmpestri $0x18, %%xmm1, %%xmm0"
            : "=c"(at)
            : [x] "r"((u64)(h & 255) * 0x0101010101010101ull), [y] "r"((u64)(s & 255) * 0x0001010101010101ull), "a"(8), "d"((h & 7) + 1)
            : "xmm0", "xmm1", "cc");
    return (u32)r ^ (u32)(r >> 32) ^ at;
}

// A list's nodes moved to four others: the next node is read first, the one at hand is used and
// linked in, and only then is the next one the one at hand. (A value computed before its register's
// earlier value is last read: the two cannot be one variable from where it is computed.)
typedef struct Link {
    struct Link *next;
    u32 key, seq;
} Link;
static Link links[64];
static Link *bucket[4];
// The loop starts at the function's first instruction: the list is an argument all the same.
// In assembly, so that the order is this one: while (p) { next = p->next; b = p->key & 3;
// p->next = bucket[b]; bucket[b] = p; p = next; }
void relink_move(Link *p, Link **to);
__asm__(".text\n.globl relink_move\nrelink_move:\n1: test %rdi, %rdi\n je 2f\n mov (%rdi), %rax\n mov 8(%rdi), %ecx\n and $3, %ecx\n"
        " mov (%rsi,%rcx,8), %rdx\n mov %rdx, (%rdi)\n mov %rdi, (%rsi,%rcx,8)\n mov %rax, %rdi\n jmp 1b\n2: xor %eax, %eax\n ret\n");
// handed_on calls what its first argument points to and never touches its second, which that
// function reads, and returns with what that function left. Who it calls is not in the code: a run
// saw it. handed_in only stores its second argument in its frame and hands the address of that to
// the function that reads it (as a function of variable arguments does): that it
// takes it is seen in who the address goes to, and in a run that calls it with another value there.
u64 handed_on(u64 (*f)(void *, u64, u64), u64 v);
u64 handed_in(u64 unused, u64 v);
// jumped_to is a function (it is called). jumps_on ends with a jump to it in place of a return, and
// jumps_only is nothing but that jump (it never names the stack pointer): neither has jumped_to's
// code as blocks of its own; both return what it returns and hand it what it takes.
u64 jumped_to(u64 v);
u64 jumps_on(u64 v, u64 w);
u64 jumps_only(u64 v);
// clears_vector clears a vector register the way compilers do (x ^ x) before it uses it: it does not
// take that register. gives_up calls a function that never returns (it is never called so), and
// the bytes after that call read registers: nobody reaches them, so gives_up takes neither, and
// the callee that never returns takes nothing from what gives_up keeps.
u64 clears_vector(u64 v);
u64 gives_up(u64 v);
// loops_back: the bytes after its call of a function that never returns restore rbp and jump to
// its entry. No path takes that jump, so what rbp holds there says nothing of rbp where the
// function is entered: the function keeps rbp. kept_over holds an address of its frame in rbx,
// then a number, and reads the number after a call that keeps rbx: no address was lost, and its
// frame is known whole.
u64 loops_back(u64 v);
u64 kept_over(u64 v);
// left_over keeps its second parameter in r14 over a call by address, then reads rdx where two
// paths meet: on one it is that parameter again, on the other what the call left there. The
// variable of rdx is not the parameter's: what a call left is no copy of anything.
u64 left_over(u64 v, u64 q, void *f);
u64 leaves_two(u64 v);
u64 handed_to(void *f, u64 v, u64 three);
__asm__(".text\n.globl handed_on\nhanded_on:\n sub $8, %rsp\n mov $3, %edx\n call *%rdi\n add $8, %rsp\n ret\n"
        ".globl left_over\nleft_over:\n push %r14\n mov %rsi, %r14\n call *%rdx\n test $1, %al\n je 1f\n mov %r14, %rdx\n"
        "1:\n lea (%rax,%rdx), %rdi\n call jumped_to\n add %r14, %rax\n pop %r14\n ret\n"
        ".globl leaves_two\nleaves_two:\n lea 1(%rdi), %rax\n lea (%rdi,%rdi,2), %rdx\n ret\n"
        ".globl handed_to\nhanded_to:\n lea (%rdx,%rsi,2), %rax\n ret\n"
        ".globl handed_in\nhanded_in:\n sub $24, %rsp\n mov %rsi, 8(%rsp)\n lea 8(%rsp), %rdi\n call handed_read\n add $24, %rsp\n ret\n"
        "handed_read:\n mov (%rdi), %rax\n add %rax, %rax\n ret\n"
        ".globl jumped_to\njumped_to:\n lea 3(%rdi,%rdi,2), %rax\n ret\n"
        ".globl jumps_on\njumps_on:\n add %rsi, %rdi\n jmp jumped_to\n"
        ".globl jumps_only\njumps_only:\n jmp jumped_to\n"
        ".globl clears_vector\nclears_vector:\n pxor %xmm0, %xmm0\n movq %xmm0, %rax\n add %rdi, %rax\n ret\n"
        ".globl gives_up\ngives_up:\n push %rbp\n mov %rsp, %rbp\n mov %rdi, %rax\n test %rdi, %rdi\n je 1f\n pop %rbp\n ret\n"
        "1:\n call never_back\n mov %r12, %rax\n add %r13, %rax\n ret\n"
        "never_back:\n push %rbx\n2:\n jmp 2b\n"
        ".globl loops_back\nloops_back:\n push %rbp\n mov %rsp, %rbp\n mov %rdi, %rax\n test %rdi, %rdi\n je 1f\n pop %rbp\n ret\n"
        "1:\n call never_back\n pop %rbp\n jmp loops_back\n"
        ".globl kept_over\nkept_over:\n push %rbx\n sub $16, %rsp\n lea 8(%rsp), %rbx\n mov %rdi, (%rbx)\n mov %rbx, %rdi\n"
        " call handed_read\n mov %rax, %rbx\n mov %rax, %rdi\n call jumped_to\n add %rbx, %rax\n add $16, %rsp\n pop %rbx\n ret\n"
        ".section .rodata\n.balign 8\n.quad in_data\n.text\n");

NI u32 relink(u32 s) {
    Link *p = 0;
    for (u32 i = 0; i < 64; i++) {
        links[i].key = s * (i + 3) >> 2;
        links[i].seq = i;
        links[i].next = p;
        p = &links[i];
    }
    bucket[0] = bucket[1] = bucket[2] = bucket[3] = 0;
    relink_move(p, bucket);
    u32 h = 0;
    for (u32 b = 0; b < 4; b++)
        for (Link *q = bucket[b]; q; q = q->next) h = h * 33 + q->key + q->seq + b;
    return h;
}

NI u32 round_(u8 *p, u64 n, u32 s) {
    fill(p, n, s);
    count(p, n);
    u32 h = hash(p, n) ^ vm(s);
    used = 0;
    Node *t = 0;
    for (u32 i = 0; i < 300; i++) t = insert(t, (u32)(p[i * 7] << 8 | p[i * 7 + 1]) & 2047);
    return h + walk(t) + tab[h & 255] + mix(h, s) + guard(p, h) + spread(h, s) + real(h, s) + relink(h ^ s) + (u32)handed_on(handed_to, h) + (u32)handed_in(h, s) + (u32)jumped_to(s) + (u32)jumps_on(h, s) + (u32)jumps_only(h) + (u32)clears_vector(s) + (u32)gives_up(h | 1) + (u32)loops_back(s | 1) + (u32)kept_over(h) + (u32)left_over(h, s, leaves_two);
}

NI void print(u32 k, u32 v) {
    char b[24];
    int n = 0;
    b[n++] = (char)('A' + k / 26 % 26);
    b[n++] = (char)('a' + k % 26);
    b[n++] = ' ';
    for (int i = 28; i >= 0; i -= 4) b[n++] = "0123456789abcdef"[v >> i & 15];
    b[n++] = '\n';
    sys3(1, 1, (long)b, n);
}

// A function with a variable number of arguments: called with one, three and six after the
// named one, the last of them on the stack.
NI u32 several(u32 n, ...) {
    __builtin_va_list rest;
    u32 h = n;
    __builtin_va_start(rest, n);
    for (u32 i = 0; i < n; i++) h = h * 31 + __builtin_va_arg(rest, u32);
    __builtin_va_end(rest);
    return h;
}

// The same, which hands its list on: who reads the words on the stack is not whom they were passed to.
NI u32 walk_rest(u32 n, __builtin_va_list *rest) {
    u32 h = n;
    while (n--) h = h * 33 ^ __builtin_va_arg(*rest, u32);
    return h;
}
NI u32 told(u32 n, ...) {
    __builtin_va_list rest;
    __builtin_va_start(rest, n);
    u32 h = walk_rest(n, &rest);
    __builtin_va_end(rest);
    return h;
}
NI u32 telling(u32 a, u32 b) { return told(8, a, b, a ^ b, a + b, a - b, a * 3, b * 5, a >> 3) + told(2, b, a); }

// The address of a record in the frame on one path and of somebody else's on another, where paths
// meet (the tail of a list whose head is a local): what is written through it is read from the frame.
typedef struct Item {
    u64 key, other, count;
    struct Item *next;
} Item;
u64 counted(Item *at, u64 how);
__asm__(".text\n.globl counted\ncounted:\n sub $40, %rsp\n movq $5, 16(%rsp)\n mov %rsp, %rcx\n test $1, %sil\n je 1f\n mov %rdi, %rcx\n"
        " test $2, %sil\n je 1f\n mov 24(%rdi), %rcx\n1: incq 16(%rcx)\n mov 16(%rsp), %rax\n add $40, %rsp\n ret\n");
NI u32 counting(u32 s) {
    static Item items[2];
    items[0].next = &items[1];
    u32 h = (u32)counted(items, s) * 7 + (u32)counted(items, s >> 2);
    return h * 31 + (u32)(items[0].count * 3 + items[1].count);
}

// A result in two registers (16 bytes by value), the second of them read through a meeting of
// paths in the caller; and a register of which a function writes one byte and reads that byte only
// (the flag of both(), a `setcc`).
typedef struct Pair {
    u64 first, second;
} Pair;
NI Pair pair(u64 a, u64 b) {
    Pair p = {a * 3 + b, 0};
    if (a & 1) p.second = b ^ (a << 7);
    return p;
}
NI void both(u8 *flag, u64 a, u64 b) { *flag = a < b; }
NI u32 halves(u32 k, u32 s) {
    Pair p = {k, s};
    u8 flag;
    if (k % 3) p = pair(k, s);
    both(&flag, p.first, p.second);
    return (u32)(p.first ^ (p.second >> 5)) + flag;
}

// A switch one case of which is also got to another way, so the switch's jump does not own it;
// and a record with bytes nobody sets (between its fields), copied whole from a frame: what the
// copy holds there is what the stack happened to hold.
NI u32 shared(u32 k, u32 s) {
    u32 r = s;
    if (k % 9 == 8) goto common;
    switch (k & 7) {
    case 0: r += 11; break;
    case 1: r ^= k; break;
    case 2: r *= 3; break;
    case 3:
    common:
        r = r * 5 + k;
        r ^= r >> 9;
        r += tab[r & 255];
        break;
    case 4: r -= k; break;
    case 5: r <<= 1; break;
    case 6: r ^= 0x5bd1e995; break;
    default: r++;
    }
    return r ^ (r >> 7);
}
typedef struct Padded {
    u32 kind;
    u64 value;
} Padded;
static Padded kept[4];
NI void set_padded(Padded *p, u32 k) {
    p->kind = k & 3;
    p->value = k * 5;
}
NI u32 padded(u32 k) {
    Padded p;
    set_padded(&p, k);
    kept[k & 3] = p;
    return kept[k & 3].kind + (u32)kept[k & 3].value;
}

// A byte read at a register's address plus one, the register then moved on by one, and the byte
// used after that: the address the read is written from is the register as it was before.
// And a function that gives a vector register beside its result, to a caller that reads both.
u32 digits(const char *text);
u64 two_kinds(u64 v);
u64 uses_two(u64 v);
__asm__(".text\n.globl digits\ndigits:\n xor %eax, %eax\n movsbl (%rdi), %ecx\n sub $48, %ecx\n cmp $9, %ecx\n ja 2f\n"
        "1:\n lea (%rax,%rax,4), %eax\n lea (%rcx,%rax,2), %eax\n movsbl 1(%rdi), %ecx\n inc %rdi\n sub $48, %ecx\n"
        " cmp $10, %ecx\n jb 1b\n2:\n ret\n"
        ".globl two_kinds\ntwo_kinds:\n lea 1(%rdi), %rax\n imul $3, %rdi, %rcx\n movq %rcx, %xmm0\n ret\n"
        ".globl uses_two\nuses_two:\n push %rbx\n mov %rdi, %rbx\n call two_kinds\n movq %xmm0, %rcx\n add %rcx, %rax\n"
        " add %rbx, %rax\n pop %rbx\n ret\n");
static char number[8] = "4071x";

// A word of memory with bits that only 64 of them hold once it is shifted.
NI u64 shifted(const u32 *p, u32 i) { return (u64)p[i & 1] << 29; }

// Values only the front end's helpers read and write: a double that goes from one function into
// the next through a caller that never names the register it is in; one that its caller only
// hands to a helper; and one on the x87 stack, whose top, moved by the called function, the
// caller reads after it.
u64 passes_on(u64 v);
u64 rounds_root(u64 v);
u64 on_x87(u64 v);
__asm__(".text\n.globl root_of\nroot_of:\n pxor %xmm0, %xmm0\n cvtsi2sdq %rdi, %xmm0\n sqrtsd %xmm0, %xmm0\n ret\n"
        ".globl eighths\neighths:\n addsd %xmm0, %xmm0\n addsd %xmm0, %xmm0\n addsd %xmm0, %xmm0\n cvttsd2siq %xmm0, %rax\n ret\n"
        ".globl passes_on\npasses_on:\n sub $8, %rsp\n call root_of\n call eighths\n add $8, %rsp\n ret\n"
        ".globl rounds_root\nrounds_root:\n push %rbx\n mov %rdi, %rbx\n call root_of\n cvtsd2siq %xmm0, %rax\n add %rbx, %rax\n pop %rbx\n ret\n"
        ".globl to_x87\nto_x87:\n push %rdi\n fildq (%rsp)\n pop %rdi\n ret\n"
        ".globl on_x87\non_x87:\n sub $24, %rsp\n call to_x87\n fnstsw 8(%rsp)\n fadd %st(0), %st\n fistpq (%rsp)\n mov (%rsp), %rax\n"
        " movzwl 8(%rsp), %ecx\n and $0x3800, %ecx\n add %rcx, %rax\n add $24, %rsp\n ret\n");

// Arguments on the stack: handed over where the caller has moved its stack pointer by what the
// text does not know; and a long double, which the called function changes where it is.
u64 deepens(u64 v, u64 w);
u64 long_twice(u64 v);
__asm__(".text\n.globl weighs\nweighs:\n mov 8(%rsp), %rax\n imul 16(%rsp), %rax\n add %rdi, %rax\n ret\n"
        ".globl deepens\ndeepens:\n push %rbp\n mov %rsp, %rbp\n mov %edi, %eax\n and $0x30, %eax\n sub %rax, %rsp\n"
        " push %rsi\n push $7\n call weighs\n mov %rbp, %rsp\n pop %rbp\n ret\n"
        ".globl twice_long\ntwice_long:\n fldt 8(%rsp)\n fadd %st(0), %st\n fstpt 8(%rsp)\n fldt 8(%rsp)\n fistpq 8(%rsp)\n"
        " mov 8(%rsp), %rax\n ret\n"
        ".globl long_twice\nlong_twice:\n push %rdi\n fildq (%rsp)\n pop %rdi\n sub $16, %rsp\n fstpt (%rsp)\n call twice_long\n"
        " add $16, %rsp\n ret\n");

// Addresses and arguments a callee is handed by ways of their own: a local's address after the
// named arguments of a function that takes a variable number, which writes there; and two words of
// the stack written by one store of a vector register.
NI u32 fills(u32 n, ...) {
    __builtin_va_list l;
    __builtin_va_start(l, n);
    u32 s = 0;
    for (u32 i = 0; i < n; i++) {
        u32 *p = __builtin_va_arg(l, u32 *);
        s += *p;
        *p = s * 3 + i;
    }
    __builtin_va_end(l);
    return s;
}
NI u32 has_filled(u32 a, u32 b) {
    u32 x = a ^ 5, y = b + 1;
    u32 s = fills(2, &x, &y);
    return s ^ x ^ (y << 1);
}
u64 both_at_once(u64 v);
__asm__(".text\n.globl both_at_once\nboth_at_once:\n sub $24, %rsp\n movq %rdi, %xmm0\n punpcklqdq %xmm0, %xmm0\n movups %xmm0, (%rsp)\n"
        " call weighs\n add $24, %rsp\n ret\n");

// A register filled with ones the way compilers do, x compared equal with x: what the function called
// before left in it is not read, and is none of its results.
u64 ones_after(u64 v);
__asm__(".text\n.globl ones_after\nones_after:\n call leaves_vector\n pcmpeqd %xmm7, %xmm7\n movq %xmm7, %rdx\n shr $40, %rdx\n add %rdx, %rax\n ret\n"
        ".globl leaves_vector\nleaves_vector:\n movq %rdi, %xmm7\n paddq %xmm7, %xmm7\n movq %xmm7, %rax\n ret\n");

// A byte written in a register a call left something in: the rest of the register is "read" to be left
// as it was, and nobody ever looks at it. And the same of the low half of a vector register, which
// CVTSI2SD writes. What the functions called left there is none of their results.
u64 byte_after(u64 v);
__asm__(".text\n.globl byte_after\nbyte_after:\n call leaves_count\n test $1, %al\n setne %cl\n or $2, %cl\n movzbl %cl, %edx\n add %rdx, %rax\n ret\n"
        ".globl leaves_count\nleaves_count:\n lea 3(%rdi), %rcx\n lea (%rcx,%rcx), %rax\n ret\n");
u64 half_after(u64 v);
__asm__(".text\n.globl half_after\nhalf_after:\n call leaves_half\n cvtsi2sd %rax, %xmm6\n addsd %xmm6, %xmm6\n cvttsd2si %xmm6, %rax\n ret\n"
        ".globl leaves_half\nleaves_half:\n movq %rdi, %xmm6\n paddq %xmm6, %xmm6\n movq %xmm6, %rax\n ret\n");

// A table of the program's, and what counts from where it is: from 0, which is no address.
static const u8 folded[16] = "0123456789abcdef";
NI u32 same_letters(const u8 *p, u32 n) {
    u64 i = 0;
    while (i < n && p[i] == folded[i]) i++;
    return (u32)i * 2 + folded[(p[0] + n) & 15];
}
// A jump in place of a return, to a function that gives one of the two results and keeps the other.
u64 both_results(u64 v);
__asm__(".text\n.globl both_results\nboth_results:\n xor %eax, %eax\n call ends_there\n lea (%rax,%rdx,2), %rax\n push %rax\n mov $9, %edi\n call gives_one\n pop %rdi\n add %rdi, %rax\n ret\n"
        ".globl ends_there\nends_there:\n lea 3(%rdi), %rdx\n lea 7(%rdi), %rdi\n jmp gives_one\n"
        ".globl gives_one\ngives_one:\n lea 5(%rdi,%rdi,4), %rax\n ret\n");

// A system call that writes where the function's own frame is: the system's name (uname).
NI u32 named(u32 k) {
    char name[390];
    name[0] = 0;
    sys3(63, (long)name, 0, 0);
    return k + (u32)name[0] * 3 + (u32)name[4];
}

// Functions no run calls (recompiler/entries.h), one for each thing that shows them: `untouched` is
// in the unwind table only and calls `by_call`, which ends with a jump back to `by_jump`; `in_data`'s
// address is in the data only, `in_code`'s in the code of that one, which calls `by_guess`. None but the
// first has unwind tables.
u64 by_call(u64 v);
__attribute__((used, noinline)) u32 untouched(u32 a) { return (u32)by_call(a) * 11 + 5; }
__asm__(".text\n.globl by_jump\nby_jump:\n lea 9(%rdi), %rax\n ret\n int3\n int3\n"
        ".globl in_code\nin_code:\n lea 1(%rdi,%rdi), %rax\n ret\n int3\n"
        ".globl by_call\nby_call:\n add $4, %rdi\n jmp by_jump\n int3\n"
        ".globl by_guess\nby_guess:\n lea 6(%rdi), %rax\n ret\n int3\n"
        ".globl in_data\nin_data:\n push %rbx\n lea in_code(%rip), %rbx\n call by_guess\n mov %rax, %rdi\n call *%rbx\n pop %rbx\n ret\n");
// And a switch of which the run takes one way: the other cases, whose addresses are in the data and
// which nobody was seen to reach, are its blocks and no functions, and what one of them calls is a
// function. The check before the jump says that the table has four words: the fifth is none of its, though
// it is a place in the function.
u64 chooses(u64 v);
__asm__(".text\n.globl chooses\nchooses:\n cmp $3, %rdi\n ja 9f\n jmp *chosen(,%rdi,8)\n1: lea 2(%rdi), %rax\n ret\n"
        "2: call by_case\n jmp 9f\n3: imul $5, %rdi, %rax\n ret\n9: xor %eax, %eax\n ret\n"
        ".globl by_case\nby_case:\n lea 3(%rdi), %rax\n ret\n"
        ".section .rodata\n.balign 8\nchosen: .quad 1b, 2b, 3b, 2b, 9b\n.text\n");
// The same without the check, as a compiler leaves it out where the program says there is no other
// case: the table is as long as it holds the function's own code, and may have more.
u64 chooses_unchecked(u64 v);
__asm__(".text\n.globl chooses_unchecked\nchooses_unchecked:\n jmp *unchecked(,%rdi,8)\n1: lea 6(%rdi), %rax\n ret\n"
        "2: lea 9(%rdi), %rax\n ret\n"
        ".section .rodata\n.balign 8\nunchecked: .quad 1b, 2b, 1b, by_case\n.text\n");

// Functions that only jump to another: what that one is handed in a vector register and on the stack
// is handed to the one that jumps, and the vector it gives is that one's result.
u64 whole_part(double v), seventh(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g);
__asm__(".text\n.globl jumps_with_vector\njumps_with_vector:\n jmp 7f\n"
        ".globl doubles\ndoubles:\n7: addsd %xmm0, %xmm0\n ret\n"
        ".globl whole_part\nwhole_part:\n push %rbx\n call jumps_with_vector\n call doubles\n cvttsd2si %xmm0, %rax\n pop %rbx\n ret\n"
        ".globl jumps_with_stack\njumps_with_stack:\n jmp 8f\n"
        ".globl seventh\nseventh:\n8: mov 8(%rsp), %rax\n add %rdi, %rax\n ret\n");
u64 jumps_with_stack(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g);
// A call through a pointer in place of a return: a jump to an address read from the program's data,
// with the arguments as they came. Whoever is there returns to the caller.
u64 jumps_by_address(u64 a, u64 b), by_pointer(u64 a, u64 b);
__asm__(".text\n.globl jumps_by_address\njumps_by_address:\n mov pointed(%rip), %rax\n jmp *%rax\n int3\n"
        ".globl by_pointer\nby_pointer:\n lea 3(%rdi,%rsi,2), %rax\n ret\n"
        ".data\n.balign 8\npointed: .quad by_pointer\n.text\n");
__attribute__((noinline)) static u32 through_jumps(u32 k) { // 0
    return (u32)whole_part((double)k) - 4 * k + (u32)jumps_with_stack(k, 0, 0, 0, 0, 0, 5) - (u32)seventh(k, 0, 0, 0, 0, 0, 5);
}
// smaller is reached by a call by address that wants nothing of it, and by the jump of picks_smaller
// through a pointer: that it gives a result is known by whom that returns to. tells_on goes on to told, of a variable number of arguments,
// with its own: it names none of them. seventh_kept reads its seventh argument where the frame is
// not known whole (rdx held an address of it, and is read after the call).
u64 picks_smaller(u64 a, u64 b), seventh_kept(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g);
u32 tells_on(u32 n, ...);
extern void (*volatile smaller_at)(u64 a, u64 b);
// before_index writes a byte at its array's start, an index and -1, as one address: counted from
// before the array, where the calls it makes leave their return address.
u64 before_index(u64 a);
__asm__(".text\n.globl picks_smaller\npicks_smaller:\n mov smaller_at(%rip), %rax\n jmp *%rax\n int3\n"
        ".type smaller, @function\nsmaller:\n mov %rdi, %rax\n cmp %rsi, %rdi\n cmova %rsi, %rax\n ret\n"
        ".globl tells_on\ntells_on:\n xor %eax, %eax\n jmp told\n"
        ".globl seventh_kept\nseventh_kept:\n sub $24, %rsp\n lea 8(%rsp), %rdx\n mov %rdi, (%rdx)\n call writes_rdx\n"
        " imul nought(%rip), %rdx\n mov 32(%rsp), %rax\n add %rdx, %rax\n add 8(%rsp), %rax\n add $24, %rsp\n ret\n"
        "writes_rdx:\n mov $5, %edx\n ret\n"
        ".globl before_index\nbefore_index:\n push %rbp\n mov %rsp, %rbp\n sub $32, %rsp\n movq $0, -32(%rbp)\n movq $0, -24(%rbp)\n"
        " mov %rdi, %rax\n and $7, %eax\n movb $3, -31(%rbp,%rax)\n movb $45, -33(%rbp,%rax)\n"
        " lea -32(%rbp), %rdi\n call sums_bytes\n leave\n ret\n"
        "sums_bytes:\n xor %eax, %eax\n xor %ecx, %ecx\n9: movzbl (%rdi,%rcx), %edx\n add %rdx, %rax\n inc %rcx\n cmp $16, %rcx\n jne 9b\n ret\n"
        ".data\n.balign 8\n.globl smaller_at\nsmaller_at: .quad smaller\nnought: .quad 0\n.text\n");
__attribute__((noinline)) static u32 through_unnamed(u32 k) { // 0
    if (picks_smaller(k, k + 9ull) != k) return 1; // (compared at once: the call by address would be shown the flags)
    smaller_at(k, 1);
    return (u32)seventh_kept(k, 0, 0, 0, 0, 0, 7) - k - 7 + (u32)before_index(k % 7 + 1) - 48 + tells_on(7, k, 1, 2, 3, 4, k, 5) - told(7, k, 1, 2, 3, 4, k, 5);
}
__attribute__((noinline)) static u32 through_pointer(u32 k) { return (u32)jumps_by_address(k, 7) - (u32)by_pointer(k, 7); } // 0

// What a call leaves in rcx, a byte of it written by the function (`sete cl`), the whole of it kept in
// the frame and a byte read again; and handed to one that reads the byte. The rest is nobody's: the
// callee gives rax alone, and the function takes rdi alone.
u64 leaves_rest(u64 a), byte_of_rest(u64 a), keeps_rest(u64 a);
__asm__(".text\n.globl leaves_rest\nleaves_rest:\n lea 5(%rdi), %rax\n imul $0x01010101, %rdi, %rcx\n ret\n"
        ".globl byte_of_rest\nbyte_of_rest:\n movzbl %cl, %eax\n add %rdi, %rax\n ret\n"
        ".globl keeps_rest\nkeeps_rest:\n push %rbp\n mov %rsp, %rbp\n push %rbx\n sub $24, %rsp\n mov %rdi, %rbx\n"
        " call leaves_rest\n test $1, %al\n sete %cl\n mov %ecx, -20(%rbp)\n mov %rbx, %rdi\n call leaves_rest\n"
        " cmpb $0, -20(%rbp)\n setne %cl\n mov %rax, %rdi\n call byte_of_rest\n"
        " add $24, %rsp\n pop %rbx\n pop %rbp\n ret\n");
__attribute__((noinline)) static u32 through_rest(u32 k) { return (u32)keeps_rest(k) - (k + 5 + (k & 1)); } // 0

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    u32 s = 1;
    for (u32 k = 0; k < ROUNDS; k++) {
        s = k < ROUNDS / 2 ? round_(buf, 65536, s) : round_(small, 2100 + k % 8 * 9, s);
        if (named(k) != k + 'L' * 3u + 'x') s++;
        s += several(1, k) + several(3, s, k, s >> 3) + several(6, k, s, k + 1, s + 1, k + 2, s + 2);
        s ^= halves(k, s);
        s += shared(k, s) + padded(k);
        number[k % 4] = (char)('0' + (s + k) % 10);
        s += digits(number) + (u32)uses_two(s ^ k);
        u32 word[2] = {s, k + 9};
        s ^= (u32)(shifted(word, s) >> 32);
        s += (u32)passes_on(s & 0xffffff) + (u32)rounds_root(s >> 9) + (u32)on_x87(s >> 3);
        s += (u32)deepens(s >> 5, k + 3) + (u32)long_twice(s >> 7);
        s += has_filled(s, k) + (u32)both_at_once(s >> 9);
        s += same_letters(k & 1 ? folded : (const u8 *)"01234x", 6) + (u32)both_results(s & 0xffff);
        s += (u32)ones_after(s >> 3);
        s += (u32)byte_after(s >> 5) + (u32)half_after(s >> 9 & 0xffff);
        s += telling(s, s >> 7) + counting(s >> 2);
        s += (u32)chooses(k >> 30) + (u32)chooses_unchecked(k >> 30) - 6;
        s += through_jumps(k) + through_pointer(k) + through_unnamed(k) + through_rest(k);
        print(k, s);
    }
    for (;;) sys3(231, 0, 0, 0);
}
