/* udsh - минимальная командная оболочка UltraDesktop (osdata/bin).
 * Стандартные POSIX-функции glibc: fork/execvp/waitpid/chdir.
 * Встроенные команды: exit, cd, help, echo, env. Остальное - внешние
 * программы из PATH (по умолчанию /bin:/osdata/bin:/usr/bin:/bin). */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>

extern char **environ;

#define UDSH_MAX_TOKENS 32
#define UDSH_LINE 1024

static int parse_line(char *line, char **tokens)
{
    int n = 0;
    char *save = NULL;
    char *tok = strtok_r(line, " \t\r\n", &save);
    while (tok && n < UDSH_MAX_TOKENS) {
        tokens[n++] = tok;
        tok = strtok_r(NULL, " \t\r\n", &save);
    }
    tokens[n] = NULL;
    return n;
}

static int run_external(char **argv)
{
    pid_t pid = fork();
    int status = 0;
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    {
        pid_t done;
        do {
            done = waitpid(pid, &status, 0);
        } while (done < 0 && errno == EINTR);
        if (done < 0)
            return 1;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 1;
}

int main(void)
{
    char line[UDSH_LINE];
    char *tokens[UDSH_MAX_TOKENS + 1];

    if (!getenv("PATH"))
        setenv("PATH", "/bin:/osdata/bin:/usr/bin", 1);

    for (;;) {
        int n, i, rc;
        fputs("udsh> ", stdout);
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin))
            break;
        n = parse_line(line, tokens);
        if (n == 0)
            continue;
        if (!strcmp(tokens[0], "exit") || !strcmp(tokens[0], "quit"))
            break;
        if (!strcmp(tokens[0], "help")) {
            puts("udsh: commands: exit cd help echo env; "
                 "everything else runs from PATH");
            continue;
        }
        if (!strcmp(tokens[0], "cd")) {
            const char *dir = n > 1 ? tokens[1] : getenv("HOME");
            if (!dir || chdir(dir) != 0)
                perror("cd");
            continue;
        }
        if (!strcmp(tokens[0], "echo")) {
            for (i = 1; i < n; i++)
                printf("%s%s", i > 1 ? " " : "", tokens[i]);
            putchar('\n');
            continue;
        }
        if (!strcmp(tokens[0], "env")) {
            for (i = 0; environ[i]; i++)
                puts(environ[i]);
            continue;
        }
        rc = run_external(tokens);
        (void)rc;
    }
    return 0;
}
