#ifndef WATCH_H
#define WATCH_H
#include <signal.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

typedef void (*watch_handler)(int);

/* Calls f (on SIGVTALRM) after 20 ms of CPU time, which a busy loop spends.
   A watchdog alarm ends the process after 10 s, so a loop that never sees
   the handler's store fails (exit 142) instead of hanging. */
static inline void watch_start(watch_handler f) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = f;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGVTALRM, &sa, NULL);
    struct itimerval it = { { 0, 0 }, { 0, 20000 } };
    setitimer(ITIMER_VIRTUAL, &it, NULL);
    alarm(10);
}
#endif
