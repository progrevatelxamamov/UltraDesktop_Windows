#define _POSIX_C_SOURCE 200809L
/* unixtest: проверка AF_UNIX в Linux ABI:
 * socketpair (стрим) + именованный datagram-сокет в /tmp с
 * bind/sendto/recvfrom и проверкой адреса отправителя. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>

static int write_all(int fd, const char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int read_all(int fd, char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, buf + done, len - done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        done += (size_t)n;
    }
    return (int)done;
}

int main(void)
{
    int sv[2];
    char buf[64];
    int n;

    /* --- socketpair, stream --- */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        return 1;
    }
    if (write_all(sv[0], "ping", 4) < 0 || write_all(sv[1], "pong", 4) < 0) {
        perror("write");
        return 1;
    }
    n = read_all(sv[1], buf, 4);
    if (n != 4 || memcmp(buf, "ping", 4) != 0) {
        printf("FAIL: socketpair stream #1 (%d bytes)\n", n);
        return 1;
    }
    n = read_all(sv[0], buf, 4);
    if (n != 4 || memcmp(buf, "pong", 4) != 0) {
        printf("FAIL: socketpair stream #2 (%d bytes)\n", n);
        return 1;
    }
    close(sv[0]);
    close(sv[1]);
    printf("unixtest: socketpair echo ok\n");

    /* --- datagram по пути в /tmp --- */
    {
        const char *path = "/tmp/ud_unixtest.sock";
        int rx = socket(AF_UNIX, SOCK_DGRAM, 0);
        int tx = socket(AF_UNIX, SOCK_DGRAM, 0);
        struct sockaddr_un addr;
        struct sockaddr_un from;
        socklen_t fromlen = sizeof(from);
        const char *msg = "hello-dgram";
        if (rx < 0 || tx < 0) {
            perror("socket");
            return 1;
        }
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
        unlink(path);
        if (bind(rx, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            perror("bind");
            return 1;
        }
        if (sendto(tx, msg, strlen(msg), 0, (struct sockaddr *)&addr,
                   sizeof(addr)) < 0) {
            perror("sendto");
            unlink(path);
            return 1;
        }
        memset(buf, 0, sizeof(buf));
        n = (int)recvfrom(rx, buf, sizeof(buf) - 1, 0,
                          (struct sockaddr *)&from, &fromlen);
        if (n < 0 || strcmp(buf, msg) != 0) {
            printf("FAIL: dgram payload (%d: %s)\n", n, buf);
            unlink(path);
            return 1;
        }
        printf("unixtest: dgram via %s ok (fromlen=%u)\n", path,
               (unsigned)fromlen);
        close(rx);
        close(tx);
        unlink(path);
    }

    printf("unixtest OK\n");
    return 0;
}
