#define _POSIX_C_SOURCE 200809L
/* sigtest: проверка сигнальной подсистемы Linux ABI:
 * signal()/sigaction-обработчик, raise(), блокировка/разблокировка
 * сигналов (sigprocmask) и доставка после разблокировки. */
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t got_usr1;
static volatile sig_atomic_t got_usr2;

static void on_usr1(int signo)
{
    (void)signo;
    got_usr1 = 1;
}

static void on_usr2(int signo)
{
    (void)signo;
    got_usr2 = 1;
}

int main(void)
{
    struct sigaction sa;
    sigset_t set, oldset, pending;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_usr1;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, NULL) < 0) {
        perror("sigaction");
        return 1;
    }
    if (signal(SIGUSR2, on_usr2) == SIG_ERR) {
        perror("signal");
        return 1;
    }

    /* обычная доставка */
    if (raise(SIGUSR1) < 0 || !got_usr1) {
        printf("FAIL: SIGUSR1 handler not delivered\n");
        return 1;
    }
    printf("sigtest: SIGUSR1 delivered\n");

    /* заблокированный сигнал не доставляется, pending его видит */
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    if (sigprocmask(SIG_BLOCK, &set, &oldset) < 0) {
        perror("sigprocmask BLOCK");
        return 1;
    }
    if (raise(SIGUSR2) < 0) {
        perror("raise");
        return 1;
    }
    if (got_usr2) {
        printf("FAIL: blocked SIGUSR2 delivered early\n");
        return 1;
    }
    if (sigpending(&pending) < 0 || !sigismember(&pending, SIGUSR2)) {
        printf("FAIL: SIGUSR2 not in pending set\n");
        return 1;
    }
    printf("sigtest: blocked SIGUSR2 pending, not delivered\n");

    /* разблокировка -> доставка */
    if (sigprocmask(SIG_SETMASK, &oldset, NULL) < 0) {
        perror("sigprocmask SETMASK");
        return 1;
    }
    if (!got_usr2) {
        printf("FAIL: SIGUSR2 not delivered after unblock\n");
        return 1;
    }
    printf("sigtest: SIGUSR2 delivered after unblock\n");

    printf("sigtest OK\n");
    return 0;
}
