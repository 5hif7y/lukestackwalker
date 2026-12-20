// An i386 target for the samplers: a 32-bit program on a 64-bit system. It
// uses no C library, so building it takes only a gcc that accepts -m32, without
// 32-bit libraries installed; system calls go through int 0x80.
//
// It burns the CPU in burn32_alpha, called by burn32_beta, for three seconds:
// the test looks for both names, the source lines of the first and the call
// between them, which the unwinder finds from the CFI of an i386 program.

#define SYS_EXIT_GROUP 252
#define SYS_CLOCK_GETTIME 265
#define CLOCK_MONOTONIC 1

struct timespec32 {
    long tv_sec;
    long tv_nsec;
};

static long sys2(long nr, long a, long b) {
    long r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b) : "memory");
    return r;
}

static long seconds(void) {
    struct timespec32 t = { 0, 0 };
    sys2(SYS_CLOCK_GETTIME, CLOCK_MONOTONIC, (long)&t);
    return t.tv_sec;
}

volatile unsigned burn32_sink;

__attribute__((noinline)) unsigned burn32_alpha(unsigned rounds) {
    unsigned acc = 1;
    for (unsigned i = 1; i <= rounds; ++i) {
        acc = acc * 1103515245u + i;
        acc ^= acc >> 13;
    }
    return acc;
}

__attribute__((noinline)) void burn32_beta(void) {
    burn32_sink += burn32_alpha(200000);
}

__attribute__((noreturn, force_align_arg_pointer)) void _start(void) {
    const long end = seconds() + 3;
    while (seconds() < end) burn32_beta();
    sys2(SYS_EXIT_GROUP, 0, 0);
    for (;;) {
    }
}
