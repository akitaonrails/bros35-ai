// Guest setjmp / longjmp (runtime/cpu.h RT_SETJMP). Super Mario Bros. 35's Lua raises its errors with longjmp back to
// a pcall's setjmp, and glslc recovers from compile errors the same way. A longjmp lands in the middle of a recompiled
// function, which no dispatch can enter: so each setjmp call site is a host __builtin_setjmp in the calling C function
// (tools/gen.py find_setjmp), and longjmp restores the guest registers kept for that jmp_buf and returns there through
// the host buffer. The host frames dropped on the way are recompiled code and HLE stubs, as with the kernel's unwind.
#include "hle.h"

// One per live setjmp, per thread, found by the guest jmp_buf's address. A jmp_buf is live while the frame that called
// setjmp is: one whose guest sp is below the current setjmp's (a deeper frame) has returned, and its slot is free.
typedef struct {
    uint64_t key;       // the guest jmp_buf (0: free)
    uint64_t x[12];     // x19-x30 (x30: the return address, after the call)
    uint64_t sp;
    uint64_t d[8];      // d8-d15
    uint64_t age;
    jmp_buf host;       // the call site's setjmp (runtime/cpu.h RT_SETJMP)
} SjSlot;

#define SJ_SLOTS 64
static __thread SjSlot t_sj[SJ_SLOTS];
static __thread uint64_t t_sj_age;

jmp_buf *rt_sj_enter(Cpu *c) {
    uint64_t key = c->x[0];
    SjSlot *s = NULL, *oldest = NULL;
    for (int i = 0; i < SJ_SLOTS && !s; i++)
        if (t_sj[i].key == key) s = &t_sj[i];
    for (int i = 0; i < SJ_SLOTS && !s; i++)
        if (!t_sj[i].key || t_sj[i].sp < c->sp) s = &t_sj[i];
    if (!s) {
        for (int i = 0; i < SJ_SLOTS; i++)
            if (!oldest || t_sj[i].age < oldest->age) oldest = &t_sj[i];
        static int warned;
        if (!warned++) LOG("[sjlj] more than %d setjmp buffers live on one thread: the oldest is dropped\n", SJ_SLOTS);
        s = oldest;
    }
    s->key = key;
    memcpy(s->x, &c->x[19], sizeof s->x);
    s->sp = c->sp;
    for (int i = 0; i < 8; i++) s->d[i] = (uint64_t)c->v[8 + i];
    s->age = ++t_sj_age;
    return &s->host;
}

static void guest_longjmp(Cpu *c) {
    uint64_t key = c->x[0];
    int val = (int)c->x[1];
    for (int i = 0; i < SJ_SLOTS; i++) {
        SjSlot *s = &t_sj[i];
        if (s->key != key) continue;
        memcpy(&c->x[19], s->x, sizeof s->x);
        c->sp = s->sp;
        for (int k = 0; k < 8; k++) c->v[8 + k] = s->d[k];
        c->x[0] = val ? (uint64_t)val : 1;
#ifdef _WIN32
        longjmp(s->host, 1);
#else
        _longjmp(s->host, 1);
#endif
    }
    FATAL("longjmp to %llx: no setjmp for it on this thread (lr=%llx)\n", (unsigned long long)key,
          (unsigned long long)c->x[30]);
}

// The sdk's own longjmp (gen.py --hle runtime/hle/hle_symbols.txt: its body calls these) and the imports of it
void hle_longjmp(Cpu *c) { guest_longjmp(c); }
void hle__longjmp(Cpu *c) { guest_longjmp(c); }
HLE_FUNC("longjmp", sj_longjmp) { guest_longjmp(c); }
HLE_FUNC("_longjmp", sj__longjmp) { guest_longjmp(c); }
