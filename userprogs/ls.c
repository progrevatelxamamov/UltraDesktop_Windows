/* ls - список каталога (по умолчанию "."). Имена по одному на строку,
 * каталоги помечаются суффиксом '/'. Только DIR(3)/stat(2) из glibc. */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

static int cmp_str(const void *a, const void *b)
{
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

static int ls_dir(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *de;
    char **names = NULL;
    size_t n = 0, cap = 0, i;
    if (!d) {
        perror(path);
        return 1;
    }
    while ((de = readdir(d)) != NULL) {
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            names = (char **)realloc(names, cap * sizeof(*names));
            if (!names) {
                perror("realloc");
                closedir(d);
                return 1;
            }
        }
        names[n++] = strdup(de->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof(*names), cmp_str);
    for (i = 0; i < n; i++) {
        struct stat st;
        char full[1024];
        const char *suffix = "";
        snprintf(full, sizeof(full), "%s/%s", path, names[i]);
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
            suffix = "/";
        printf("%s%s\n", names[i], suffix);
        free(names[i]);
    }
    free(names);
    return 0;
}

int main(int argc, char **argv)
{
    int i, rc = 0;
    if (argc < 2)
        return ls_dir(".");
    for (i = 1; i < argc; i++) {
        struct stat st;
        if (stat(argv[i], &st) != 0) {
            perror(argv[i]);
            rc = 1;
        } else if (S_ISDIR(st.st_mode)) {
            if (argc > 2)
                printf("%s:\n", argv[i]);
            if (ls_dir(argv[i]) != 0)
                rc = 1;
        } else {
            puts(argv[i]);
        }
    }
    return rc;
}
