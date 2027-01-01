#ifndef VFS_VIRT_H
#define VFS_VIRT_H

/* API виртуальных файловых деревьев /proc и /sys.
 *
 * Драйвер регистрирует узлы по пути относительно корня ФС:
 *   vfs_virt_file(VIRT_FS_SYS, "class/power_supply/BAT0/status", gen, ctx);
 *   vfs_virt_link(VIRT_FS_SYS, "class/net/eth0/device", fn, ctx);
 *   vfs_virt_dir(VIRT_FS_SYS, "block", list, ctx);   // список строится при чтении
 *
 * Содержимое файла формируется при open(): gen пишет текст через vfs_virt_printf.
 * Динамические каталоги (list) вызываются при readdir и lookup и отдают
 * детей через vfs_virt_emit_*. Ссылаться в ctx лучше на ID (например disk->id),
 * а не на указатель: объект может исчезнуть во время работы. */

#include <fs/vfs.h>
#include <stddef.h>
#include <stdint.h>

#define VIRT_FS_PROC 0
#define VIRT_FS_SYS  1

struct vfs_virt_out;
struct vfs_virt_lister;

typedef void (*vfs_virt_gen_fn)(struct vfs_virt_out *o, void *ctx);
typedef int (*vfs_virt_link_fn)(char *buf, size_t size, void *ctx);
typedef void (*vfs_virt_list_fn)(struct vfs_virt_lister *l, void *ctx);

int vfs_virt_file(int fs, const char *path, vfs_virt_gen_fn gen, void *ctx);
int vfs_virt_link(int fs, const char *path, vfs_virt_link_fn fn, void *ctx);
int vfs_virt_dir(int fs, const char *path, vfs_virt_list_fn list, void *ctx);
int vfs_virt_remove(int fs, const char *path);

/* Вывод в генераторах. */
void vfs_virt_printf(struct vfs_virt_out *o, const char *fmt, ...);
void vfs_virt_puts(struct vfs_virt_out *o, const char *s);
void vfs_virt_write(struct vfs_virt_out *o, const void *data, size_t n);

/* Дети динамического каталога. */
void vfs_virt_emit_file(struct vfs_virt_lister *l, const char *name,
                        vfs_virt_gen_fn gen, void *ctx);
void vfs_virt_emit_link(struct vfs_virt_lister *l, const char *name,
                        vfs_virt_link_fn fn, void *ctx);
void vfs_virt_emit_dir(struct vfs_virt_lister *l, const char *name,
                       vfs_virt_list_fn list, void *ctx);

/* Создать корни /proc и /sys и зарегистрировать встроенные узлы
 * (вызывается из vfs_init до монтирования). */
void vfs_virt_init(void);

/* Регистрация по подсистемам (определены в соответствующих файлах). */
void vfs_procfs_register(void);
void vfs_sysfs_register(void);

#endif
