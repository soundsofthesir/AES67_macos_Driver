// Linux stand-in for <sys/event.h>, for the portable test build only. There
// is no kqueue here: kqueue() fails, and CriticalWait falls back to
// mach_wait_until(), as it does on a Mac that can't make one.
#pragma once
#include <stdint.h>
#include <time.h>

struct kevent {
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    intptr_t data;
    void* udata;
};

#define EVFILT_TIMER (-7)
#define EV_ADD 0x0001
#define EV_ONESHOT 0x0010
#define EV_ERROR 0x4000
#define NOTE_ABSOLUTE 0x00000008
#define NOTE_CRITICAL 0x00000020
#define NOTE_MACHTIME 0x00000100

#define EV_SET(event, a, b, c, d, e, f) \
    do {                                \
        (event)->ident = (a);           \
        (event)->filter = (b);          \
        (event)->flags = (c);           \
        (event)->fflags = (d);          \
        (event)->data = (e);            \
        (event)->udata = (f);           \
    } while (0)

static inline int kqueue(void) { return -1; }

static inline int kevent(int, const struct kevent*, int, struct kevent*, int, const struct timespec*) {
    return -1;
}
