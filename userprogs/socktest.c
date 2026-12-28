/* socktest - проверка TCP loopback и poll(2) на сокетах: серверный
 * процесс fork+listen+accept (перед accept - poll с таймаутом), клиент
 * connect/send/recv. Только стандартные <sys/socket.h> обёртки glibc.
 * На UltraDesktop это ход через Linux-ABI сокетный слой ядра (lwIP). */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <ctype.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int make_listener(int *port_out)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int one = 1;
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* эфемерный порт */
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
        return -1;
    if (listen(fd, 4) != 0)
        return -1;
    if (getsockname(fd, (struct sockaddr *)&addr, &len) != 0)
        return -1;
    *port_out = ntohs(addr.sin_port);
    return fd;
}

static void upper(char *s, ssize_t n)
{
    ssize_t i;
    for (i = 0; i < n; i++)
        s[i] = (char)toupper((unsigned char)s[i]);
}

int main(void)
{
    int port = 0;
    int listener = make_listener(&port);
    pid_t pid;
    int status = 0;
    if (listener < 0) {
        perror("listener setup");
        return 1;
    }
    printf("listening on 127.0.0.1:%d\n", port);

    pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        struct pollfd pfd;
        int conn, rc;
        char buf[256];
        ssize_t n;
        pfd.fd = listener;
        pfd.events = POLLIN;
        rc = poll(&pfd, 1, 5000);
        if (rc <= 0 || !(pfd.revents & POLLIN))
            _exit(3);
        conn = accept(listener, NULL, NULL);
        if (conn < 0)
            _exit(4);
        n = recv(conn, buf, sizeof(buf) - 1, 0);
        if (n <= 0)
            _exit(5);
        buf[n] = 0;
        upper(buf, n);
        if (send(conn, buf, (size_t)n, 0) != n)
            _exit(6);
        close(conn);
        _exit(0);
    }

    {
        int c = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr;
        char buf[256];
        ssize_t n;
        const char *msg = "hello, sockets";
        if (c < 0) {
            perror("socket");
            return 1;
        }
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons((uint16_t)port);
        if (connect(c, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            perror("connect");
            return 1;
        }
        if (send(c, msg, strlen(msg), 0) != (ssize_t)strlen(msg)) {
            perror("send");
            return 1;
        }
        n = recv(c, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            perror("recv");
            return 1;
        }
        buf[n] = 0;
        printf("client sent: %s\n", msg);
        printf("client got:  %s\n", buf);
        close(c);
    }
    close(listener);
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        return 1;
    }
    printf("server exit=%d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}
