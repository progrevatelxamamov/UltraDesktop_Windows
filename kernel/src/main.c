#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <limine.h>
#include <flanterm/flanterm.h>
#include <flanterm/flanterm_backends/fb.h>
#include <stb.h>
#include <klog.h>
#include <kterm.h>
#include <kpcontrol.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/malloc.h>
#include <cpu/gdt.h>
#include <cpu/idt.h>
#include <drv/drvf.h>
#include <drv/drvm.h>
#include <drv/drivers/ahci.h>
#include <drv/drivers/nvme.h>
#include <drv/drivers/ps2.h>
#include <drv/drivers/rtl8168.h>
#include <drv/drivers/rtc.h>
#include <cpu/pic.h>
#include <cpu/timers/pit.h>
#include <uacpi/uacpi.h>
#include <uacpi/event.h>
#include <services/hal_apic.h>
#include <services/irqservice.h>
#include <scheduler/scheduler.h>
#include <process/process.h>
#include <syscall/syscall.h>
#include <drm/drm.h>
#include <drv/nvidia.h>
#include <drv/xhci.h>
#include <drv/intel.h>
#include <services/irqservice.h>
#include <services/diskservice.h>
#include <fs/vfs.h>
#include <services/bootcmd.h>
#include <services/inoutservice.h>
#include <services/inoutservice.h>
#include <services/netservice.h>
#include <services/globaltimeservice.h>
#include <lwip/init.h>
#include <lwip/dhcp.h>
#include <lwip/netif.h>
#include <lwip/arch/sys_arch.h>
#include <lwip/init.h>

// Set the base revision to 6, this is recommended as this is the latest
// base revision described by the Limine boot protocol specification.
// See specification for further info.

__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(6);

// The Limine requests can be placed anywhere, but it is important that
// the compiler does not optimise them away, so, usually, they should
// be made volatile or equivalent, _and_ they should be accessed at least
// once or marked as used with the "used" attribute as done here.

__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request acpi_request = {
    .id = LIMINE_RSDP_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST_ID,
    .revision = 0
};

__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_cmdline_request cmdline_request = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID,
    .revision = 0
};

struct limine_framebuffer *boot_framebuffer_n(int n);
int boot_framebuffer_count(void);

struct limine_framebuffer *boot_framebuffer(void) {
    return boot_framebuffer_n(0);
}

/* n-й GOP-кадр Limine (0 - первый монитор, 1 - второй, если прошивка
   завела два; нужно Intel-драйверу для второго выхода) */
struct limine_framebuffer *boot_framebuffer_n(int n) {
    if (framebuffer_request.response == NULL ||
        n < 0 || (uint64_t)n >= framebuffer_request.response->framebuffer_count)
        return NULL;
    return framebuffer_request.response->framebuffers[n];
}

int boot_framebuffer_count(void) {
    if (framebuffer_request.response == NULL)
        return 0;
    return (int)framebuffer_request.response->framebuffer_count;
}

/* Limine-модуль по суффиксу пути или module_string; данные уже в ОЗУ.
   Нужно загрузчику прошивки NVIDIA (модули boot():/firmware/nvidia/...):
   не зависит от смонтированного корня VFS. */
static bool limine_suffix_match(const char *s, const char *suffix)
{
    size_t sl = 0, pl = 0;
    if (!s || !suffix)
        return false;
    while (s[sl])
        ++sl;
    while (suffix[pl])
        ++pl;
    if (pl == 0 || sl < pl)
        return false;
    return __builtin_memcmp(s + sl - pl, suffix, pl) == 0;
}

const void *boot_module_find(const char *suffix, uint64_t *size_out)
{
    if (!module_request.response)
        return NULL;
    uint64_t n = module_request.response->module_count;
    for (uint64_t i = 0; i < n; ++i) {
        struct limine_file *f = module_request.response->modules[i];
        if (!f)
            continue;
        if (limine_suffix_match(f->path, suffix) ||
            limine_suffix_match(f->string, suffix)) {
            if (size_out)
                *size_out = f->size;
            return f->address;
        }
    }
    return NULL;
}

bool boot_is_module_base(const void *p)
{
    if (!p || !module_request.response)
        return false;
    uint64_t n = module_request.response->module_count;
    for (uint64_t i = 0; i < n; ++i) {
        struct limine_file *f = module_request.response->modules[i];
        if (f && f->address == p)
            return true;
    }
    return false;
}

// Finally, define the start and end markers for the Limine requests.
// These can also be moved anywhere, to any .c file, as seen fit.

__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

// Halt and catch fire function.
static void hcf(void) {
    for (;;) {
        asm ("hlt");
    }
}

// Scale an 8-bit colour channel value to the size the framebuffer gives the
// channel and move it into place within a pixel.
static uint32_t fb_channel(uint8_t value, uint8_t mask_size, uint8_t mask_shift) {
    uint64_t max = ((uint64_t)1 << mask_size) - 1;
    return (uint32_t)((value * max / 255) << mask_shift);
}

// Build a pixel from 8-bit red, green and blue values following the channel
// layout of the framebuffer.
static uint32_t fb_pixel(struct limine_framebuffer *fb, uint8_t red, uint8_t green, uint8_t blue) {
    return fb_channel(red, fb->red_mask_size, fb->red_mask_shift)
         | fb_channel(green, fb->green_mask_size, fb->green_mask_shift)
         | fb_channel(blue, fb->blue_mask_size, fb->blue_mask_shift);
}

// Print a nice pattern to a framebuffer as an example.
static void fb_pattern(struct limine_framebuffer *fb) {
    volatile uint32_t *fb_ptr = fb->address;
    for (size_t y = 0; y < fb->height; y++) {
        for (size_t x = 0; x < fb->width; x++) {
            uint8_t nX = x * 255 / fb->width;
            uint8_t nY = y * 255 / fb->height;
            fb_ptr[y * (fb->pitch / 4) + x] = fb_pixel(fb, 0, nY, nX);
        }
    }
}

#define FLATERMS_COUNT_MAX 64
struct flanterm_context *flaterms_context[FLATERMS_COUNT_MAX];
uint64_t flaterms_count = 0;

/* Резервный спинлок на случай выхода display_num за пределы KPRINTF_MAX_DISPLAYS */
static kp_spinlock_t s_display_locks[FLATERMS_COUNT_MAX] = {0};
static kp_spinlock_t s_fallback_lock = {0};

/* ========================================================================= */
/*                   IRQ-БЕЗОПАСНЫЙ СПИНЛОК С ЗАЩИТОЙ ОТ DEADLOCK            */
/* ========================================================================= */

static inline void kprintf_spin_lock(kp_spinlock_t *l, uint64_t *rflags) {
    /* Запрещаем прерывания на локальном ядре, чтобы обработчик IRQ 
     * не попытался повторно захватить этот же спинлок */
    *rflags = kp_irq_save_disable();

    /* Защитный счетчик: если ядро паникует (Kernel Panic / Exception) 
     * прямо внутри flanterm, не уходим в бесконечный hang */
    uint32_t emergency_timeout = 10000000;

    while (__atomic_test_and_set(&l->locked, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("pause");
        if (--emergency_timeout == 0) {
            /* Пробиваем блокировку в экстренной ситуации (например, при дампе паники) */
            break;
        }
    }
}

static inline void kprintf_spin_unlock(kp_spinlock_t *l, uint64_t rflags) {
    __atomic_clear(&l->locked, __ATOMIC_RELEASE);
    kp_irq_restore(rflags);
}

/* ========================================================================= */
/*                            ПОТОКОБЕЗОПАСНЫЙ KPRINTF                       */
/* ========================================================================= */

void kprintf(uint64_t display_num, const char *fmt, ...) {
    if (!fmt) return;

    /* 1. Валидация номера дисплея */
    uint64_t max_displays = get_avalible_display_count();
    if (display_num >= max_displays) {
        return;
    }

    /* 2. Форматирование строки на локальном стеке (полностью параллельно) */
    char buf[512];
    va_list args;
    va_start(args, fmt);
    int len = stbsp_vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    if (len <= 0) {
        return;
    }

    /* Защита от переполнения буфера */
    if (len >= (int)sizeof(buf)) {
        len = (int)sizeof(buf) - 1;
    }

    /* 3. Выбираем спинлок для целевого дисплея */
    kp_spinlock_t *lock = (display_num < FLATERMS_COUNT_MAX) 
                          ? &s_display_locks[display_num] 
                          : &s_fallback_lock;

    /* 4. КРИТИЧЕСКАЯ СЕКЦИЯ: атомарный вывод в терминал */
    uint64_t rflags;
    kprintf_spin_lock(lock, &rflags);

    if (flaterms_context[display_num] != NULL) {
        flanterm_write(flaterms_context[display_num], buf, (size_t)len);
    }

    kprintf_spin_unlock(lock, rflags);
}

uint64_t get_max_display_count(void) { return FLATERMS_COUNT_MAX; }
uint64_t get_avalible_display_count(void) { return flaterms_count; }

uint32_t default_bg = 0x1E1E2E;
uint32_t default_fg = 0xCDD6F4;

#define kernel_stack_size 4
void* kernel_stack;

// The following will be our kernel's entry point.
// If renaming kmain() to something else, make sure to change the
// linker script accordingly.

void hexdump(const void *data, size_t size) {
    const uint8_t *p = (const uint8_t *)data;

    for (size_t i = 0; i < size; i += 16) {
        kprintf(0, "%04x:  ", (uint32_t)i);

        for (size_t j = 0; j < 16; j++) {
            if (i + j < size) {
                kprintf(0, "%02x ", p[i + j]);
            } else {
                kprintf(0, "   ");
            }

            if (j == 7) {
                kprintf(0, " ");
            }
        }

        kprintf(0, " |");

        for (size_t j = 0; j < 16; j++) {
            if (i + j < size) {
                uint8_t c = p[i + j];
                if (c >= 32 && c <= 126) {
                    kprintf(0, "%c", (char)c);
                } else {
                    kprintf(0, ".");
                }
            }
        }

        kprintf(0, "|\n\r");
    }
}

void disk_check(void) {
    disk_t *disk = disk_get_by_name("nvme0n1");
    if (!disk) {
        kprintf(0, "Disk /dev/nvme0n1 not found!\n\r");
        return;
    }

    uint8_t mbr[512];
    int res = disk_read_blocks(disk, 0, 1, mbr);

    if (res != 0) {
        kprintf(0, "Failed to read MBR! Error: %d\n\r", res);
        return;
    }

    kprintf(0, "\n\r=== MBR DUMP for /dev/%s (%s) ===\n\r", disk->name, disk->model);

    /* Выводим весь сектор на экран */
    hexdump(mbr, 512);

    /* Проверяем сигнатуру MBR */
    uint16_t signature = (uint16_t)mbr[510] | ((uint16_t)mbr[511] << 8);

    if (signature == 0xAA55) {
        kprintf(0, "\n\r[OK] Valid Boot Signature found: 0x55, 0xAA!\n\r");
    } else {
        kprintf(0, "\n\r[WARN] Invalid Boot Signature: 0x%04x (expected 0xAA55)\n\r", signature);
    }
}

void kp_acpi_work_thread(void *arg);

struct limine_rsdp_request dump_of_acpi_request;
struct limine_hhdm_request dump_of_hhdm_request;
struct limine_framebuffer_request dump_of_framebuffer_request;

void kmain(void) {
    // Ensure the bootloader actually understands our base revision (see spec).
    if (LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision) == false) {
        hcf();
    }

    // Ensure we got a framebuffer.
    if (framebuffer_request.response == NULL
     || framebuffer_request.response->framebuffer_count < 1) {
        hcf();
    }

    dump_of_acpi_request = acpi_request;
    dump_of_hhdm_request = hhdm_request;
    dump_of_framebuffer_request = framebuffer_request;

    // Print the pattern to every framebuffer.
    for (uint64_t i = 0; i < framebuffer_request.response->framebuffer_count; i++) {
        struct limine_framebuffer *lfb = framebuffer_request.response->framebuffers[i];

        for (uint64_t i = 0; i < FLATERMS_COUNT_MAX; i++) {
            if (flaterms_context[i] == NULL) {
                flaterms_context[i] = flanterm_fb_init(
                    NULL, NULL,
                    lfb->address, lfb->width, lfb->height, lfb->pitch,
                    lfb->red_mask_size, lfb->red_mask_shift,
                    lfb->green_mask_size, lfb->green_mask_shift,
                    lfb->blue_mask_size, lfb->blue_mask_shift,
                    NULL, NULL, NULL, &default_bg, &default_fg, NULL, NULL, NULL, 0, 0, 1, 0, 0, 10, 0, true
                );
                flaterms_count++;

                break;
            }
        }
    }
    
    const char msg1[] = "██╗░░░██╗██╗░░░░░████████╗██████╗░░█████╗░░░░█████╗░░██████╗\n\r";
    const char msg2[] = "██║░░░██║██║░░░░░╚══██╔══╝██╔══██╗██╔══██╗░░██╔══██╗██╔════╝\n\r";
    const char msg3[] = "██║░░░██║██║░░░░░░░░██║░░░██████╔╝███████║░░██║░░██║╚█████╗░\n\r";
    const char msg4[] = "██║░░░██║██║░░░░░░░░██║░░░██╔══██╗██╔══██║░░██║░░██║░╚═══██╗\n\r";
    const char msg5[] = "╚██████╔╝███████╗░░░██║░░░██║░░██║██║░░██║░░╚█████╔╝██████╔╝\n\r";
    const char msg6[] = "░╚═════╝░╚══════╝░░░╚═╝░░░╚═╝░░╚═╝╚═╝░░╚═╝░░░╚════╝░╚═════╝░\n\r";
    const char msg7[] = "booting...\n\r";

    for (uint64_t i = 0; i < FLATERMS_COUNT_MAX; i++) {
        if (flaterms_context[i] != NULL) {
            kprintf(i, msg1);
            kprintf(i, msg2);
            kprintf(i, msg3);
            kprintf(i, msg4);
            kprintf(i, msg5);
            kprintf(i, msg6);

            kprintf(i, "\n\r");

            kprintf(i, msg7);
        }
    }

    klog_loginfo("Physical Memory Manager starting...\n\r");
    pmm_init(memmap_request.response, hhdm_request.response->offset);
    klog_loginfo("Physical Memory Manager successfully started!\n\r");

    klog_loginfo("Virtual Memory Manager starting...\n\r");
    vmm_init(memmap_request.response, hhdm_request.response->offset);
    klog_loginfo("Virtual Memory Manager successfully started!\n\r");

    klog_loginfo("Testing Physical Memory Manager...\n\r");
    uint64_t pestpage = (uint64_t)(uintptr_t)pmm_alloc(1);
    if (!pestpage) hcf();
    struct page_table* pest_obj = (struct page_table*)(pestpage + hhdm_request.response->offset);
    pest_obj->data[0] = 123456;
    klog_loginfo("Value, %d\n\r", pest_obj->data[0]);
    if (pest_obj->data[0] == 123456) {
        klog_loginfo("Virtual Physical Manager successfully tested!\n\r");
    } else {
        klog_loginfo("Virtual Physical Manager unsuccessfully tested!\n\rHalt.\n\r");
        hcf();
    }

    klog_loginfo("Testing Virtual Memory Manager...\n\r");
    uint64_t testpage = (uint64_t)(uintptr_t)pmm_alloc(1);
    if (!testpage) hcf();
    if (vmm_map_page(get_kernel_pml4(), testpage, testpage, PTE_KERNEL_RW) != 0) hcf();
    struct page_table* test_obj = (struct page_table*)testpage;
    test_obj->data[0] = 123456;
    klog_loginfo("Value, %d\n\r", test_obj->data[0]);
    if (test_obj->data[0] == 123456) {
        klog_loginfo("Virtual Memory Manager successfully tested!\n\r");
    } else {
        klog_loginfo("Virtual Memory Manager unsuccessfully tested!\n\rHalt.\n\r");
        hcf();
    }

    klog_loginfo("Testing Heap...\n\r");
    uint64_t hpage = (uint64_t)(uintptr_t)malloc(sizeof(struct page_table));
    if (!hpage) hcf();
    struct page_table* htest_obj = (struct page_table*)hpage;
    htest_obj->data[0] = 52430009;
    klog_loginfo("Value, %d\n\r", htest_obj->data[0]);
    if (htest_obj->data[0] == 52430009) {
        klog_loginfo("Heap successfully tested!\n\r");
    } else {
        klog_loginfo("Heap unsuccessfully tested!\n\rHalt.\n\r");
        hcf();
    }

    klog_loginfo("Global Descriptor Table starting...\n\r");
    gdt_init();
    klog_loginfo("Global Descriptor Table successfully started!\n\r");

    klog_loginfo("End of init GDT (create new stack) starting...\n\r");
    void *stack_phys = pmm_alloc(kernel_stack_size);
    if (!stack_phys) hcf();
    kernel_stack = (void*)((uint64_t)(uintptr_t)stack_phys + hhdm_request.response->offset + (uint64_t)kernel_stack_size * PAGE_SIZE);
    gdt_set_rsp0((uint64_t)kernel_stack);
    klog_loginfo("End of init GDT (create new stack) successfully ended!\n\r");

    klog_loginfo("Interrupt Descriptor Table starting...\n\r");
    idt_init();
    klog_loginfo("Interrupt Descriptor Table successfully started!\n\r");

    klog_loginfo("uACPI (lite) starting...\n\r");
    uacpi_status ret;

    /*
     * Шаг 0. Сейчас у нас нет таймера, соотвественно
     * планировщик тоже работать не будет, а uACPI initialize требует его, делаем минималку инит
    */
    size_t buf_size = 4096;
    void *early_buf = malloc(buf_size);
    ret = uacpi_setup_early_table_access(early_buf, buf_size);
    if (uacpi_unlikely_error(ret)) {
        klog_loginfo("uacpi_setup_early_table_access: %s", uacpi_status_to_string(ret));
    }

    klog_loginfo("uACPI (lite) successfully started!...\n\r");

    klog_loginfo("PIC starting...\n\r");
    pic_init();
    klog_loginfo("PIC successfully started!\n\r");

    klog_loginfo("Irqservice (lite) starting...\n\r");
    irqservice_init(IRQSVC_BACKEND_PIC_PIT, 1000);
    klog_loginfo("Irqservice (lite) successfully started!\n\r");

    klog_loginfo("Irqservice (full) starting...\n\r");
    irqservice_switch(IRQSVC_BACKEND_APIC, 1000);
    klog_loginfo("Irqservice (full) successfully started!\n\r");

    klog_loginfo("Scheduler starting...\n\r");
    sched_init();
    process_init();
    syscall_init();
    irqservice_set_tick_callback(sched_tick);
    klog_loginfo("Scheduler successfully started!\n\r");

    klog_loginfo("STARTING INTERRUPTS! (sti)\n\r");
    __asm__ volatile ("sti");

    klog_loginfo("uACPI (full) starting...\n\r");
    sched_spawn(kp_acpi_work_thread, NULL, 0);
    /*
     * Шаг 1. Загружает все таблицы, поднимает подсистему событий
     * и переводит платформу в ACPI-режим.
     * Флаг 0 означает "использовать поведение по умолчанию".
     */
    ret = uacpi_initialize(0);
    if (uacpi_unlikely_error(ret)) {
        klog_loginfo("uacpi_initialize: %s", uacpi_status_to_string(ret));
    }

    /*
     * Шаг 2. Загружает AML-пространство имён: передаёт DSDT и все SSDT
     * интерпретатору для выполнения.
     */
    ret = uacpi_namespace_load();
    if (uacpi_unlikely_error(ret)) {
        klog_loginfo("uacpi_namespace_load: %s", uacpi_status_to_string(ret));
    }

    /*
     * Шаг 3. Инициализирует пространство имён: вызывает _STA/_INI
     * и _REG для зарегистрированных обработчиков operation region.
     */
    ret = uacpi_namespace_initialize();
    if (uacpi_unlikely_error(ret)) {
        klog_loginfo("uacpi_namespace_initialize: %s", uacpi_status_to_string(ret));
    }

    /*
     * Шаг 4. Сообщает uACPI, что все GPE, нужные для пробуждения,
     * помечены. Это позволяет включить GPE с AML-обработчиками,
     * которые прошивка использует для термальных событий и hotplug.
     */
    ret = uacpi_finalize_gpe_initialization();
    if (uacpi_unlikely_error(ret)) {
        klog_loginfo("uacpi_finalize_gpe_initialization: %s",
                  uacpi_status_to_string(ret));
    }
    klog_loginfo("uACPI (full) successfully started!...\n\r");

    klog_loginfo("Device finder starting...\n\r");
    drvf_init();
    klog_loginfo("Device finder successfully started!\n\r");

    klog_loginfo("Register drivers...\n\r");
    register_driver(&g_ahci_driver);
    register_driver(&g_nvme_driver);
    rtl8168_driver_register();
    nvidia_driver_register();
    intel_driver_register();   /* iGPU: выходы для fbdriver (GOP-кадры) */
    klog_loginfo("Drivers successfully registered!\n\r");

    /* GSP поднимается в отдельном потоке: прошивки читаются с ESP, FWSEC и
       загрузка GSP могут занять секунды, экран трогать нельзя. */
    if (nvidia_card_count() > 0)
        sched_spawn(nvidia_gsp_autoboot_thread, NULL, 0);

    klog_loginfo("Inoutserivce starting...\n\r");
    inout_init();
    inout_set_screen_bounds(framebuffer_request.response->framebuffers[0]->width, framebuffer_request.response->framebuffers[0]->height);
    klog_loginfo("Inoutserivce successfully started!\n\r");

    /* xHCI (USB): свой поток перечисления/опроса - клавиатура, мышь,
       флешки. Регистрируем после inout_init: поток сразу пишет в сервис. */
    xhci_driver_register();

    klog_loginfo("LWIP and OSLlwip starting...\n\r");
    sys_init();
    lwip_init();
    klog_loginfo("LWIP and OSLlwip successfully started!\n\r");

    klog_loginfo("Globaltimeservice starting...\n\r");
    time_init();
    klog_loginfo("Globaltimeservice successfully started!\n\r");

    klog_loginfo("PS/2 keyboard and mouse driver starting...\n\r");
    klog_loginfo("If it froze, press any key\n\r");
    irqservice_enable_irq(1);
    irqservice_enable_irq(12);
    ps2_init();
    klog_loginfo("PS/2 keyboard and mouse driver successfully started!...\n\r");

    klog_loginfo("RTC starting...\n\r");
    rtc_init();
    klog_loginfo("RTC successfully started!\n\r");

    klog_loginfo("Drivers init starting...\n\r");
    drm_init(); /* ДО drvm_init: пробы регистрируют DRM-устройства (intel/nvidia),
                   поздний drm_init занулял реестр и терял их все */
    drvm_init();
    klog_loginfo("Drivers init successfully started!\n\r");

    if (cmdline_request.response && cmdline_request.response->cmdline)
        klog_loginfo("Kernel cmdline: %s\n\r", cmdline_request.response->cmdline);
    bootcmd_parse(cmdline_request.response ? cmdline_request.response->cmdline : NULL);
    bootcmd_resolve();

    klog_loginfo("VFS starting...\n\r");
    vfs_init();
    klog_loginfo("VFS successfully started!\n\r");

    drm_register_simplefb();

    klog_loginfo("System is booted!\n\r");

    // disk_check();

    klog_loginfo("Execute kterm (KERNEL MODE)\n\r");
    sched_spawn(net_thread, NULL, 0);
    sched_spawn(kterm_main, NULL, 0);

    // We're done, just hang...
    hcf();
}
