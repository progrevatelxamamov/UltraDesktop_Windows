/* UltraDesktop - минимальный /bin/sh только для popen(3).
 *
 * Настоящая оболочка пользователя - udsh. Этот sh нужен программам, которые
 * зовут popen/system (glibc всегда исполняет "/bin/sh" -c ...): в первую
 * очередь Xvfb запускает так xkbcomp при старте. Поддерживает: -c строка,
 * кавычки '...' "..." и \экранирование, редиректы >, >>, <, 2>, 2>&1, >&2
 * (приклеенные и раздельные), цепочки через ; && || и фон через &. Одна
 * команда без разделителей исполняется прямым execvp (процесс заменяется -
 * пайпы popen достаются программе как свои stdin/stdout), цепочки - fork+wait.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/wait.h>

#define MAXTOK 128
#define MAXLINE 8192

static char line[MAXLINE];
static char *tokv[MAXTOK + 1];
static int tokq[MAXTOK]; /* слово содержало кавычки: оператором не является */
static int ntok;

/* Разобрать строку на слова с учётом кавычек. ';' и '&' вне кавычек -
 * отдельные токены-разделители (кроме '&' сразу после '>', где это 2>&1). */
static int tokenize(const char *s)
{
    char *out = line;
    char *end = line + sizeof(line) - 1;
    int in_sq = 0, in_dq = 0, started = 0;
    ntok = 0;
    while (*s && ntok < MAXTOK) {
        char c = *s++;
        if (in_sq) {
            if (c == '\'') { in_sq = 0; continue; }
            if (out < end) *out++ = c;
            continue;
        }
        if (in_dq) {
            if (c == '"') { in_dq = 0; continue; }
            /* В "..." бэкслеш экранирует только $ ` " \ - иначе буква как есть. */
            if (c == '\\' && *s && (*s == '$' || *s == '`' || *s == '"' || *s == '\\'))
                c = *s++;
            if (out < end) *out++ = c;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n') {
            if (started) {
                *out++ = 0;
                ntok++;
                started = 0;
            }
            continue;
        }
        /* Разделители команд. */
        if (c == ';' || (c == '&' && !(started && out > line && out[-1] == '>'))) {
            if (started) {
                *out++ = 0;
                ntok++;
                started = 0;
            }
            if (ntok >= MAXTOK) break;
            tokv[ntok] = out;
            *out++ = c;
            if (c == '&' && *s == '&') { s++; *out++ = '&'; }
            *out++ = 0;
            ntok++;
            continue;
        }
        if (c == '|' && *s == '|' && !started) {
            tokv[ntok] = out;
            *out++ = '|';
            *out++ = '|';
            *out++ = 0;
            ntok++;
            s++;
            continue;
        }
        if (!started) { started = 1; tokv[ntok] = out; tokq[ntok] = 0; }
        if (c == '\'') { in_sq = 1; tokq[ntok] = 1; continue; }
        if (c == '"') { in_dq = 1; tokq[ntok] = 1; continue; }
        if (c == '\\' && *s) c = *s++;
        if (out < end) *out++ = c;
    }
    if (started) {
        *out++ = 0;
        ntok++;
    }
    tokv[ntok] = NULL;
    return ntok;
}

static int is_sep(const char *t)
{
    return !strcmp(t, ";") || !strcmp(t, "&") || !strcmp(t, "&&") || !strcmp(t, "||");
}

/* Применить редирект. fd - целевой дескриптор, target - файл, append - >>. */
static int do_redirect(int fd, const char *target, int append, int reading)
{
    int flags = reading ? O_RDONLY : (O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC));
    int f = open(target, flags, 0666);
    if (f < 0)
        return -1;
    if (f != fd) {
        if (dup2(f, fd) < 0) { close(f); return -1; }
        close(f);
    }
    return 0;
}

/* Выполнить один сегмент [lo,hi): редиректы + execvp. Не возвращается при
 * успешном exec (или _exit(127)); при ошибке редиректа - _exit(1). */
static void run_segment(int lo, int hi)
{
    char **cmd = malloc(sizeof(char *) * (hi - lo + 1));
    int i, ncmd = 0;
    if (!cmd)
        _exit(127);
    for (i = lo; i < hi; i++) {
        char *t = tokv[i];
        const char *p = t;
        int fd, append = 0, reading = 0;
        const char *target = NULL;

        if (!tokq[i] && !strcmp(t, "2>&1")) { dup2(1, 2); continue; }
        if (!tokq[i] && (!strcmp(t, "1>&2") || !strcmp(t, ">&2"))) { dup2(2, 1); continue; }

        fd = -1;
        if (!tokq[i] && *p >= '0' && *p <= '9' && (p[1] == '>' || p[1] == '<')) { fd = *p - '0'; p++; }
        if (!tokq[i] && (*p == '>' || *p == '<')) {
            reading = (*p == '<');
            if (fd < 0) fd = reading ? 0 : 1;
            p++;
            if (*p == '>') { append = 1; p++; }
            target = *p ? p : NULL;
            if (!target) {
                if (i + 1 >= hi) { fprintf(stderr, "sh: нет файла для редиректа\n"); _exit(2); }
                target = tokv[++i];
            }
            if (do_redirect(fd, target, append, reading) < 0) {
                fprintf(stderr, "sh: %s: %s\n", target, strerror(errno));
                _exit(1);
            }
            continue;
        }
        cmd[ncmd++] = t;
    }
    cmd[ncmd] = NULL;
    if (ncmd == 0)
        _exit(0);
    execvp(cmd[0], cmd);
    fprintf(stderr, "sh: %s: %s\n", cmd[0], strerror(errno));
    _exit(127);
}

int main(int argc, char **argv)
{
    int i, lo, status = 0, ran = 0;
    const char *sep_before = ";"; /* что связывает предыдущий сегмент с этим */

    if (argc < 3 || strcmp(argv[1], "-c") != 0) {
        fprintf(stderr, "sh: только режим -c (mini-sh для popen)\n");
        return 127;
    }
    tokenize(argv[2]);

    /* Одна команда без разделителей - прямой exec без форка (путь popen). */
    if (!ran) {
        int has_sep = 0;
        for (i = 0; i < ntok; i++)
            if (!tokq[i] && is_sep(tokv[i])) { has_sep = 1; break; }
        if (!has_sep) {
            run_segment(0, ntok);
            return 127; /* недостижимо при успешном exec */
        }
        ran = 1;
    }

    for (lo = 0; lo < ntok; ) {
        int hi = lo, run = 1;
        const char *sep_after = NULL;
        while (hi < ntok && (tokq[hi] || !is_sep(tokv[hi])))
            hi++;
        if (hi < ntok)
            sep_after = tokv[hi];

        if (lo > 0 || hi > lo) {
            if (!strcmp(sep_before, "&&") && status != 0) run = 0;
            if (!strcmp(sep_before, "||") && status == 0) run = 0;
            if (run && hi > lo) {
                pid_t pid = fork();
                if (pid == 0) {
                    run_segment(lo, hi);
                    _exit(127);
                }
                if (pid < 0)
                    return 127;
                if (sep_after && !strcmp(sep_after, "&")) {
                    status = 0; /* фон не ждём */
                } else {
                    int st = 0;
                    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) ;
                    if (WIFEXITED(st)) status = WEXITSTATUS(st);
                    else if (WIFSIGNALED(st)) status = 128 + WTERMSIG(st);
                    else status = 1;
                }
            }
        }
        if (!sep_after)
            break;
        sep_before = sep_after;
        lo = hi + 1;
    }
    return status;
}
