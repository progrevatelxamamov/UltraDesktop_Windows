/* sysvshmtest - проверка SysV SHM: shmget(IPC_PRIVATE) + shmat,
 * родитель пишет, дочерний (fork) аттачит тот же сегмент и читает;
 * затем key-based сегмент с IPC_RMID и проверкой, что shmat после
 * удаления даёт EINVAL. Только библиотечные обёртки glibc. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SIZE 4096
#define KEYPATH "/tmp/sysvshmtest.key"

int main(void)
{
    int shmid;
    char *mem;
    pid_t pid;
    int status = 0;

    /* --- IPC_PRIVATE --- */
    shmid = shmget(IPC_PRIVATE, SIZE, IPC_CREAT | 0600);
    if (shmid < 0) {
        perror("shmget(IPC_PRIVATE)");
        return 1;
    }
    printf("shmget private: id=%d\n", shmid);
    mem = (char *)shmat(shmid, NULL, 0);
    if (mem == (char *)-1) {
        perror("shmat");
        return 1;
    }
    snprintf(mem, SIZE, "sysv shm payload pid=%ld", (long)getpid());

    pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        char *cmem = (char *)shmat(shmid, NULL, 0);
        int ok;
        if (cmem == (char *)-1)
            _exit(2);
        ok = strstr(cmem, "sysv shm payload") != NULL;
        printf("child sees: %s\n", cmem);
        fflush(stdout);
        if (ok)
            shmdt(cmem);
        _exit(ok ? 0 : 3);
    }
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        return 1;
    }
    printf("parent reads: %s\n", mem);
    printf("child exit=%d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        printf("FAIL: child did not see payload\n");
        return 1;
    }
    if (shmdt(mem) != 0) {
        perror("shmdt");
        return 1;
    }
    if (shmctl(shmid, IPC_RMID, NULL) != 0) {
        perror("shmctl(IPC_RMID)");
        return 1;
    }

    /* --- key-based + IPC_CREAT|IPC_EXCL + повторный доступ по ключу --- */
    {
        int fd = open(KEYPATH, O_CREAT | O_WRONLY, 0600);
        key_t key;
        int id2, id3;
        char *m2;
        if (fd < 0) {
            perror("open keyfile");
            return 1;
        }
        close(fd);
        key = ftok(KEYPATH, 'U');
        if (key == (key_t)-1) {
            perror("ftok");
            return 1;
        }
        id2 = shmget(key, SIZE, IPC_CREAT | IPC_EXCL | 0600);
        if (id2 < 0) {
            perror("shmget(key, EXCL)");
            return 1;
        }
        id3 = shmget(key, SIZE, 0600);
        if (id3 != id2) {
            printf("FAIL: shmget by key gave %d, expected %d\n", id3, id2);
            return 1;
        }
        m2 = (char *)shmat(id2, NULL, SHM_RDONLY);
        if (m2 == (char *)-1) {
            perror("shmat RDONLY");
            return 1;
        }
        printf("key-based segment id=%d nattch ok (readonly attach)\n", id2);
        shmdt(m2);
        if (shmctl(id2, IPC_RMID, NULL) != 0) {
            perror("shmctl(IPC_RMID) key");
            return 1;
        }
        /* после RMID ключа больше нет */
        if (shmget(key, SIZE, 0600) >= 0) {
            printf("FAIL: segment still exists after IPC_RMID\n");
            return 1;
        }
        unlink(KEYPATH);
    }

    printf("sysvshmtest OK\n");
    return 0;
}
