/* shmtest - проверка POSIX shared memory: родитель пишет в shm_open/mmap,
 * дочерний процесс (fork) читает ту же MAP_SHARED область. Только
 * стандартные <sys/mman.h> обёртки glibc (shm_open -> memfd в ядре). */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SHM_NAME "/udshmtest"
#define SHM_SIZE 4096

int main(void)
{
    int fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0600);
    char *mem;
    pid_t pid;
    int status = 0;
    if (fd < 0) {
        perror("shm_open");
        return 1;
    }
    if (ftruncate(fd, SHM_SIZE) != 0) {
        perror("ftruncate");
        return 1;
    }
    mem = (char *)mmap(NULL, SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    snprintf(mem, SHM_SIZE, "UltraDesktop shared memory, pid=%ld", (long)getpid());

    pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        /* Дочерний видит ту же область: печатает и выходит по содержимому. */
        printf("child sees: %s\n", mem);
        fflush(stdout);
        _exit(strstr(mem, "UltraDesktop") != NULL ? 0 : 2);
    }
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        return 1;
    }
    printf("parent reads: %s\n", mem);
    printf("child exit=%d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    munmap(mem, SHM_SIZE);
    close(fd);
    shm_unlink(SHM_NAME);
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}
