/* scmtest - проверка SCM_RIGHTS на AF_UNIX:
 * 1) stream socketpair: sendmsg с pipe-fd, recvmsg получает рабочий
 *    дескриптор (пишем в него - родитель читает из парного конца).
 * 2) stream: передача memfd с данными через границу receive (права
 *    приходят только когда recv проходит offset передачи).
 * 3) datagram socketpair: fd едет вместе с датаграммой.
 * Только стандартные sendmsg/recvmsg/cmsg обёртки glibc. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>

static int send_fd(int sock, int fd, const char *tag)
{
    char buf[16];
    struct iovec iov = { .iov_base = buf, .iov_len = snprintf(buf, sizeof(buf), "%s", tag) };
    struct msghdr mh;
    union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } ctrl;
    struct cmsghdr *c;
    int datafd = fd;
    ssize_t n;

    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctrl.b;
    mh.msg_controllen = sizeof(ctrl.b);
    c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &datafd, sizeof(int));

    do {
        n = sendmsg(sock, &mh, 0);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? -1 : 0;
}

/* Возвращает принятый fd или -1; *tag_out - принятый текстовый кусок. */
static int recv_fd(int sock, char *tag_out, size_t tag_cap)
{
    char buf[64];
    struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) - 1 };
    struct msghdr mh;
    union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } ctrl;
    struct cmsghdr *c;
    ssize_t n;
    int got = -1;

    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctrl.b;
    mh.msg_controllen = sizeof(ctrl.b);

    do {
        n = recvmsg(sock, &mh, 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return -1;
    buf[n] = 0;
    if (tag_out) {
        strncpy(tag_out, buf, tag_cap - 1);
        tag_out[tag_cap - 1] = 0;
    }
    for (c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len >= CMSG_LEN(sizeof(int))) {
            memcpy(&got, CMSG_DATA(c), sizeof(int));
        }
    }
    return got;
}

static int test_stream_pipe(void)
{
    int sv[2], pfd[2], got;
    char tag[32], rbuf[16];
    ssize_t n;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 || pipe(pfd) < 0) {
        perror("socketpair/pipe");
        return 1;
    }
    if (send_fd(sv[0], pfd[1], "pipe-tag") != 0) {
        perror("sendmsg stream pipe");
        return 1;
    }
    close(pfd[1]);
    got = recv_fd(sv[1], tag, sizeof(tag));
    if (got < 0) {
        printf("FAIL: stream recvmsg gave no fd\n");
        return 1;
    }
    printf("stream: got fd=%d tag='%s'\n", got, tag);
    if (strcmp(tag, "pipe-tag") != 0) {
        printf("FAIL: stream tag mismatch\n");
        return 1;
    }
    /* принятый конец - тот же pipe: пишем, читаем из родительского pfd[0] */
    if (write(got, "via-scm", 7) != 7) {
        perror("write to received fd");
        return 1;
    }
    close(got);
    n = read(pfd[0], rbuf, sizeof(rbuf) - 1);
    if (n != 7 || memcmp(rbuf, "via-scm", 7) != 0) {
        printf("FAIL: stream pipe payload (%zd)\n", n);
        return 1;
    }
    close(pfd[0]);
    close(sv[0]);
    close(sv[1]);
    printf("scmtest stream pipe ok\n");
    return 0;
}

static int test_stream_offset(void)
{
    /* Данные идут двумя кусками; fd привязан к концу второго.
     * Первый recv (только первый кусок) прав не получает, второй - получает. */
    int sv[2], pfd[2], got;
    char buf[8];
    char dummy_tag[32];
    ssize_t n;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 || pipe(pfd) < 0) {
        perror("socketpair/pipe");
        return 1;
    }
    if (write(sv[0], "AAAA", 4) != 4) {
        perror("write AAAA");
        return 1;
    }
    if (send_fd(sv[0], pfd[1], "BBBB") != 0) {
        perror("sendmsg BBBB");
        return 1;
    }
    close(pfd[1]);

    /* recv ровно 4 байта обычным read - SCM не должен всплыть и не должен потеряться */
    n = read(sv[1], buf, 4);
    if (n != 4 || memcmp(buf, "AAAA", 4) != 0) {
        printf("FAIL: first chunk (%zd)\n", n);
        return 1;
    }
    got = recv_fd(sv[1], dummy_tag, sizeof(dummy_tag));
    if (got < 0 || strcmp(dummy_tag, "BBBB") != 0) {
        printf("FAIL: offset-delivered fd/tag (got=%d tag='%s')\n", got, dummy_tag);
        return 1;
    }
    printf("stream offset: fd delivered at 2nd chunk, tag='%s'\n", dummy_tag);
    close(got);
    close(pfd[0]);
    close(sv[0]);
    close(sv[1]);
    printf("scmtest stream offset ok\n");
    return 0;
}

static int test_dgram(void)
{
    int sv[2], pfd[2], got;
    char tag[32];

    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0 || pipe(pfd) < 0) {
        perror("socketpair/pipe");
        return 1;
    }
    if (send_fd(sv[0], pfd[0], "dg-tag") != 0) {
        perror("sendmsg dgram");
        return 1;
    }
    got = recv_fd(sv[1], tag, sizeof(tag));
    if (got < 0 || strcmp(tag, "dg-tag") != 0) {
        printf("FAIL: dgram fd/tag (got=%d tag='%s')\n", got, tag);
        return 1;
    }
    printf("dgram: got fd=%d tag='%s'\n", got, tag);
    /* дескриптор - читающий конец того же pipe: закрываем свой оригинал,
     * пишем в sv-пару... проверяем просто что fd валиден и это pipe */
    {
        char c;
        /* в pipe никто не писал: read принятого конца pfd[0]... он read-end.
         * Писать некуда (pfd[1] у нас есть) - пишем и читаем через принятый. */
        if (write(pfd[1], "z", 1) != 1 || read(got, &c, 1) != 1 || c != 'z') {
            printf("FAIL: dgram fd not the right pipe end\n");
            return 1;
        }
    }
    close(got);
    close(pfd[0]);
    close(pfd[1]);
    close(sv[0]);
    close(sv[1]);
    printf("scmtest dgram ok\n");
    return 0;
}

int main(void)
{
    if (test_stream_pipe() != 0)
        return 1;
    if (test_stream_offset() != 0)
        return 1;
    if (test_dgram() != 0)
        return 1;
    printf("scmtest OK\n");
    return 0;
}
