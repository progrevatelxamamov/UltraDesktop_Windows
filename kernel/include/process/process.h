#ifndef PROCESS_H
#define PROCESS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <fs/vfs.h>
#include <scheduler/scheduler.h>
#include <mm/vmm.h>

#define PROCESS_MAX_FDS        1024
#define PROCESS_PATH_MAX       256
#define USER_VA_LIMIT          0x00007FFFFFFFFFFFULL
#define PROCESS_MMAP_BASE      0x7F0000000000ULL
#define PROCESS_STACK_TOP      0x7FFFFFFFF000ULL
#define PROCESS_STACK_SIZE     (8ULL << 20)
#define PROCESS_LIB_BASE       0x555555554000ULL

#define PROT_NONE              0x0
#define PROT_READ              0x1
#define PROT_WRITE             0x2
#define PROT_EXEC              0x4

#define MAP_SHARED             0x01
#define MAP_PRIVATE            0x02
#define MAP_FIXED              0x10
#define MAP_ANONYMOUS          0x20
#define MAP_DEVICE             0x1000

#define OFD_KIND_VFS           0
#define OFD_KIND_DRM           1
#define OFD_KIND_FB            2

struct process;

struct open_file_desc {
    struct vfs_file *file;
    int vfd;
    uint32_t flags;
    int kind;
    int drm_index;
    int refcount;
    uint64_t pos;
};

typedef struct cred {
    vfs_uid_t uid;
    vfs_uid_t euid;
    vfs_gid_t gid;
    vfs_gid_t egid;
} cred_t;

struct vm_region {
    uint64_t start;
    uint64_t end;
    uint32_t prot;
    uint32_t flags;
    struct vm_region *next;
};

struct process {
    uint64_t pid;
    uint64_t ppid;
    cred_t cred;
    uint64_t pml4_phys;
    struct page_table *pml4;
    struct open_file_desc **fds;
    char cwd[PROCESS_PATH_MAX];
    char exepath[PROCESS_PATH_MAX];
    int exit_code;
    bool exited;
    bool destroyed;
    int thread_count;
    uint64_t brk_start;
    uint64_t brk_cur;
    uint64_t mmap_next;
    uint64_t lib_next;
    uint64_t entry;
    uint64_t stack_top;
    struct vm_region *regions;
    struct process *parent;
    struct process *children;
    struct process *child_next;
    struct process *next_all;
    struct process *next_zombie;
};

void process_init(void);
struct process *process_create(struct process *parent);
void process_reset_mm(struct process *p);
struct process *process_current(void);
struct process *process_by_pid(uint64_t pid);
void process_set_pid(struct process *p, uint64_t pid);
void process_list_foreach(void (*cb)(struct process *p, void *ctx), void *ctx);

int process_fd_install(struct process *p, struct open_file_desc *ofd);
int process_fd_open_vfs(struct process *p, const char *path, int flags, vfs_mode_t mode);
struct open_file_desc *process_fd_get(struct process *p, int fd);
int process_fd_close(struct process *p, int fd);
int process_fd_dup(struct process *p, int oldfd);
int process_fd_dup2(struct process *p, int oldfd, int newfd);
void process_setup_stdio(struct process *p);
void process_apply_creds(struct process *p);
void process_ofd_release(struct open_file_desc *ofd);

uint32_t process_prot_to_pte(uint32_t prot);
uint64_t process_translate(struct process *p, uint64_t va);
void *process_kva(struct process *p, uint64_t va);
int process_add_region(struct process *p, uint64_t start, uint64_t end,
                       uint32_t prot, uint32_t flags);
uint64_t process_anon_map(struct process *p, uint64_t addr, uint64_t size,
                          uint32_t prot, uint32_t flags);
int process_unmap(struct process *p, uint64_t addr, uint64_t size);
int process_mprotect(struct process *p, uint64_t addr, uint64_t size, uint32_t prot);
int process_brk(struct process *p, uint64_t addr);
uint64_t process_map_page_at(struct process *p, uint64_t va, uint32_t prot);

int process_fork(struct process *parent, struct interrupt_frame *frame,
                 uint64_t *child_pid_out);
void process_exit(struct process *p, int code);
void process_on_thread_exit(thread_t *t);
void process_reap_zombies(void);
struct process *process_find_child(struct process *parent, uint64_t pid);
int process_child_wait(struct process *parent, uint64_t pid, int *code_out,
                       uint64_t *pid_out);
void process_free_shell(struct process *p);

#endif
