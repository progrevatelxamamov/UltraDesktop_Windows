/* cat - вывести файлы (или stdin) как есть. Стандартный glibc stdio. */
#include <stdio.h>

static int cat_stream(FILE *fp)
{
    unsigned char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        if (fwrite(buf, 1, n, stdout) != n)
            return 1;
    }
    return ferror(fp) ? 1 : 0;
}

int main(int argc, char **argv)
{
    int i, rc = 0;
    if (argc < 2)
        return cat_stream(stdin);
    for (i = 1; i < argc; i++) {
        FILE *fp = fopen(argv[i], "rb");
        if (!fp) {
            perror(argv[i]);
            rc = 1;
            continue;
        }
        if (cat_stream(fp) != 0) {
            perror(argv[i]);
            rc = 1;
        }
        fclose(fp);
    }
    return rc;
}
