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
#define OFD_KIND_SOCKET        3
#define OFD_KIND_EPOLL         4
#define OFD_KIND_MEMFD         5
#define OFD_KIND_PIPE          6
#define OFD_KIND_TIMERFD       7
#define OFD_KIND_EVENTFD       8
#define OFD_KIND_SIGNALFD      9
#define OFD_KIND_INOTIFY       10
#define OFD_KIND_PIDFD         11
#define OFD_KIND_UNXSOCK       12
#define OFD_KIND_IORING        13
#define OFD_KIND_MQ            14

/* Внутренний флаг региона: страницы принадлежат объекту (memfd), unmap их
   не освобождает; aux держит ссылку на объект. */
#define REGION_SHARED_PAGES    0x40000000u
/* Регион - присоединённый SysV SHM-сегмент (sys_shm.c): shmdt ищет по биту. */
#define REGION_SYSV_SHM        0x20000000u
/* Внутренний бит в flags открытого файла: FD_CLOEXEC (O_CLOEXEC из open). */
#define OFD_CLOEXEC            0x80000000u

struct process;
struct memfd_obj;
struct file_map_obj;

struct open_file_desc {
    struct vfs_file *file;
    int vfd;
    uint32_t flags;
    int kind;
    int drm_index;
    int refcount;
    uint64_t pos;
    int lwip_sock;              /* OFD_KIND_SOCKET: дескриптор lwIP */
    void *obj;                  /* epoll_set* / memfd_obj* / pipe_obj* */
    char path[PROCESS_PATH_MAX]; /* абсолютный путь (для *at и /proc/self/fd) */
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
    uint64_t file_off; /* смещение в бэкенде (memfd/файл), 0 иначе */
    void *aux;         /* memfd_obj* или file_map_obj*; держит ссылку */
    struct vm_region *next;
};

/* Объект memfd/shm_open: физические страницы, общие между процессами. */
struct memfd_obj {
    uint64_t *pages; /* массив физ. адресов страниц */
    uint32_t npages; /* выделено страниц */
    uint64_t size;   /* размер файла */
    int refs;        /* OFD + регионы + реестр shm */
    int seals;
    char name[64];
    struct memfd_obj *next; /* реестр /dev/shm по имени */
};

struct memfd_obj *memfd_create_obj(const char *name);
void memfd_ref(struct memfd_obj *o);
void memfd_unref(struct memfd_obj *o);
int memfd_truncate_obj(struct memfd_obj *o, uint64_t size);
int memfd_ensure_obj(struct memfd_obj *o, uint64_t page_index);
/* Чтение/запись по смещению; возвращает байты или -errno. */
int64_t memfd_pread_obj(struct memfd_obj *o, void *buf, uint64_t count,
                        uint64_t off);
int64_t memfd_pwrite_obj(struct memfd_obj *o, const void *buf, uint64_t count,
                         uint64_t off);
/* Реестр shm_open: находит/создаёт по имени, возвращает с ссылкой. */
struct memfd_obj *shm_registry_get(const char *name, bool create);
int shm_registry_remove(const char *name);

/* Файловый mmap: регионы держат OFD (ссылка), MAP_SHARED пишется обратно. */
struct file_map_obj {
    struct open_file_desc *ofd;
    int refs;           /* регионы, держащие объект */
    uint64_t orig_size; /* размер файла при mmap: за границу не пишем */
};

/* Пробуждение futex-ожидающих по адресу (sys_linux.c): CLONE_CHILD_CLEARTID. */
void futex_wake_addr(struct process *p, uint64_t uaddr, int n);
void file_map_ref(struct file_map_obj *o);
void file_map_unref(struct file_map_obj *o);

/* Действие процесса при получении сигнала (kernel_sigaction из rt_sigaction). */
struct sig_action {
    uint64_t handler;   /* 0 = SIG_DFL, 1 = SIG_IGN, иначе адрес обработчика */
    uint64_t flags;     /* SA_* */
    uint64_t restorer;
    uint64_t mask;      /* дополнительно блокируемые на время обработчика */
};

#define SIG_DFL_HANDLER 0
#define SIG_IGN_HANDLER 1

struct process {
    uint64_t pid;
    uint64_t ppid;
    uint64_t pgid; /* группа процессов */
    uint64_t sid;  /* сессия */
    cred_t cred;
    uint64_t pml4_phys;
    struct page_table *pml4;
    struct open_file_desc **fds;
    uint8_t *fd_cloexec;               /* FD_CLOEXEC для каждого fd (не на OFD) */
    char cwd[PROCESS_PATH_MAX];
    char exepath[PROCESS_PATH_MAX];
    int exit_code;
    uint64_t cpu_ns;                   /* приблизительное CPU-время процесса (по тикам) */
    uint64_t child_cpu_ns;             /* CPU-время уже собранных детей (для RUSAGE_CHILDREN) */
    uint64_t rlim_cur[16];             /* soft-лимиты ресурсов (индекс = RLIMIT_*) */
    uint64_t rlim_max[16];             /* hard-лимиты */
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
    /* --- сигналы (sys_signals.c) --- */
    struct sig_action sig_actions[65]; /* 1..64; [0] не используется */
    uint64_t sig_pending;              /* бит signo-1 */
    struct {
        int32_t code;
        uint32_t pid;
        uint32_t uid;
        uint64_t value;
    } sigq[65];                        /* siginfo последнего отправителя */
    bool stopped;                      /* SIGSTOP/TSTP: процесс остановлен */
    int stop_signal;                   /* каким сигналом остановлен */
    bool stop_reported;                /* WUNTRACED уже сообщил родителю */
    int exit_signal;                   /* 0 - обычный exit, иначе signo смерти */
    uint64_t altstack_sp;              /* sigaltstack */
    uint32_t altstack_size;
    int altstack_flags;                /* SS_ONSTACK (1) */
    void *seccomp_filter;              /* struct sock_filter_prog* (sys_extra.c) */
    uint64_t ptrace_tracer;            /* pid трассировщика, 0 = нет */
    bool ptrace_stopped;               /* остановлен под ptrace */
    char comm[16];                     /* prctl PR_SET_NAME */
    int pdeath_signal;                 /* PR_SET_PDEATHSIG: сигнал при смерти родителя */
    int dumpable;                      /* PR_SET_DUMPABLE (0 в хранилище = дефолт 1 при чтении) */
    int no_new_privs;                  /* PR_SET_NO_NEW_PRIVS */
    int securebits;                    /* PR_SET_SECUREBITS */
    uint64_t cap_dropped;              /* PR_CAPBSET_DROP: биты сброшенных capability */
    uint32_t personality;              /* personality(2) */
    char chroot_path[PROCESS_PATH_MAX]; /* chroot(2): префикс всех абсолютных путей */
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
int process_add_region_ex(struct process *p, uint64_t start, uint64_t end,
                          uint32_t prot, uint32_t flags, void *aux,
                          uint64_t file_off);
/* Освобождение объектов видов OFD из process_ofd_release (sys_linux.c). */
void epoll_obj_release(void *obj);
void socket_obj_release(int lwip_sock);
void pipe_obj_release(void *obj);
void extra_ofd_release(int kind, void *obj); /* timerfd/eventfd/.../iouring */
int process_madvise(struct process *p, uint64_t addr, uint64_t size, int advice);
uint64_t process_mremap(struct process *p, uint64_t old_addr, uint64_t old_size,
                        uint64_t new_size, uint64_t flags, uint64_t new_addr);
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
/* Расширенное ожидание: *sig_out = signo смерти сигналом (0 - обычный exit),
   *stop_out = signo остановки (0 - нет). Возврат как у process_child_wait,
   плюс 2 = ребёнок остановлен (WUNTRACED). */
#define PROCESS_WAIT_NOWAIT 0x01000000 /* waitid WNOWAIT: не собирать ребёнка */
/* Блокировки записей (fcntl F_SETLK): тип 0=RDLCK, 1=WRLCK, 2=UNLCK; [start,end). */
struct process_lock_info {
    int type;
    int64_t start;
    int64_t end;
    uint64_t owner;
};
bool process_lock_find_conflict(const char *path, uint64_t owner, int type,
                                int64_t start, int64_t end,
                                struct process_lock_info *out);
int process_lock_apply(const char *path, uint64_t owner, int type,
                       int64_t start, int64_t end);
void process_lock_release_owner(uint64_t owner);
void process_lock_release_path(uint64_t owner, const char *path);
int process_child_wait_full(struct process *parent, uint64_t pid, int options,
                            int *code_out, uint64_t *pid_out, int *sig_out,
                            int *stop_out, uint64_t *cpu_ns_out);
int process_child_wait_ex(struct process *parent, uint64_t pid, int options,
                          int *code_out, uint64_t *pid_out, int *sig_out,
                          int *stop_out);
void process_free_shell(struct process *p);

#endif
