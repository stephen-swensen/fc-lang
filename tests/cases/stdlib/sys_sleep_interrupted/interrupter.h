#ifndef INTERRUPTER_H
#define INTERRUPTER_H
#include <signal.h>
#include <string.h>
#include <sys/time.h>

static volatile sig_atomic_t interrupter_count;

static void interrupter_handler(int sig) {
    (void)sig;
    interrupter_count++;
}

/* Raises SIGALRM every 5 ms. The handler is installed without SA_RESTART,
   so each signal interrupts a sleep in progress. */
static inline void interrupter_start(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = interrupter_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval it = { { 0, 5000 }, { 0, 5000 } };
    setitimer(ITIMER_REAL, &it, NULL);
}

static inline void interrupter_stop(void) {
    struct itimerval it = { { 0, 0 }, { 0, 0 } };
    setitimer(ITIMER_REAL, &it, NULL);
}

static inline int interrupter_signals(void) {
    return (int)interrupter_count;
}

#endif
