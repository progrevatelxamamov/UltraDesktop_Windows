// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#ifndef NVIDIA_H
#define NVIDIA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <drv/drvf.h>
#include <drm/drm.h>

#define NVIDIA_VENDOR_ID        0x10DE
#define NVIDIA_FIRST_GSP_CHIPSET 0x162

typedef void (*nvidia_log_fn)(const char *line);

struct nvidia_chip_id {
    uint16_t chipset;
    uint8_t revision;
};

struct nvidia_rom_info {
    bool valid;
    uint16_t vendor;
    uint16_t device;
    uint32_t image_bytes;
    uint8_t code_type;
    bool last_image;
};

struct nvidia_falcon_regs {
    uint32_t cpuctl;
    uint32_t riscv_cpuctl;
    uint32_t mailbox0;
    uint32_t mailbox1;
    uint32_t os;
};

struct nvidia_state_regs {
    uint32_t gfw_mask;
    uint32_t gfw_boot;
    uint32_t boot_stage_3;
    uint32_t memory_range;
    uint32_t usable_mb;
    uint32_t display_fuse;
    uint32_t vga_workspace;
    uint32_t wpr2_lo;
    uint32_t wpr2_hi;
    struct nvidia_falcon_regs gsp;
    struct nvidia_falcon_regs sec2;
};

struct nvidia_card_state {
    bool gfw_readable;
    bool gfw_done;
    bool display_present;
    bool wpr2_set;
    bool vga_workspace_valid;
    bool ecc;
    uint8_t gfw_progress;
    uint32_t vidmem_mb;
    uint32_t usable_mb;
    uint64_t wpr2_lo;
    uint64_t wpr2_hi;
    uint64_t vga_workspace;
};

struct nvidia_falcon_state {
    bool falcon_readable;
    bool riscv_readable;
    bool halted;
    bool riscv_active;
    bool riscv_halted;
};

struct nvidia_card {
    bool found;
    device_t *dev;
    uint64_t bar0;
    uint64_t bar1;
    uint64_t bar3;
    bool memory_decode;
    bool mmio_ok;
    uint32_t boot0;
    uint32_t boot42;
    struct nvidia_chip_id chip;
    struct nvidia_rom_info rom;
    struct drm_device *drm;
};

bool nvidia_is_bad_read(uint32_t v);
bool nvidia_is_bad_read_nonzero(uint32_t v);
struct nvidia_chip_id nvidia_decode_boot0(uint32_t boot0);
const char *nvidia_chip_name(uint16_t chipset);
const char *nvidia_family_name(uint16_t chipset);
struct nvidia_rom_info nvidia_parse_rom(const uint8_t *rom, int len);
struct nvidia_card_state nvidia_decode_state(const struct nvidia_state_regs *r);
struct nvidia_falcon_state nvidia_decode_falcon(uint32_t cpuctl,
                                                 uint32_t riscv_cpuctl);
uint64_t nvidia_usable_fb_bytes(uint16_t chipset,
                                const struct nvidia_card_state *s);
uint64_t nvidia_vga_workspace_base(uint64_t fb_bytes,
                                   const struct nvidia_card_state *s);
bool nvidia_needs_gsp(uint16_t chipset);
bool nvidia_driver_supports_chip(uint16_t chipset);

void nvidia_driver_register(void);
int nvidia_card_count(void);
struct nvidia_card *nvidia_card_get(int index);
struct nvidia_state_regs nvidia_read_state_regs(const struct nvidia_card *card);
uint32_t nvidia_read_gsp_fuse(const struct nvidia_card *card, uint8_t ucode_id);
uint32_t nvidia_read_engine_fuse(const struct nvidia_card *card,
                                       uint32_t engine_id, uint8_t ucode_id);
uint32_t nvidia_read_vbios(const struct nvidia_card *card, uint8_t *buf,
                           uint32_t cap);
uint32_t nvidia_reg_read(uint64_t bar0, uint32_t off);
void nvidia_reg_write(uint64_t bar0, uint32_t off, uint32_t v);
uint64_t nvidia_alloc_below(uint32_t pages, uint64_t limit);
void nvidia_free_below(uint64_t phys, uint32_t pages);
void nvidia_klog_line(const char *line);

#define NVIDIA_IMAGE_PC_AT 0x00
#define NVIDIA_IMAGE_EFI   0x03
#define NVIDIA_IMAGE_NBSI  0x70
#define NVIDIA_IMAGE_FWSEC 0xE0

struct nvidia_rom_image {
    uint32_t offset;
    uint32_t size;
    uint8_t type;
};

struct nvidia_rom_layout {
    struct nvidia_rom_image images[16];
    int count;
    bool complete;
    bool truncated;
    const char *problem;
};

struct nvidia_fwsec_info {
    bool found;
    const char *problem;
    uint32_t section_offset;
    uint32_t lookup_offset;
    uint32_t ucode_offset;
    uint32_t descriptor_size;
    uint32_t stored_size;
    uint32_t imem_size;
    uint32_t dmem_size;
    uint8_t descriptor_version;
    uint8_t ucode_id;
    uint8_t signature_count;
    uint32_t pkc_data_offset;
    uint32_t interface_offset;
    uint32_t imem_phys_base;
    uint32_t dmem_phys_base;
    uint16_t engine_mask;
    uint16_t signature_versions;
};

struct nvidia_fwsec_plan {
    bool ok;
    const char *problem;
    uint32_t fuse_version;
    uint32_t signature_index;
    uint32_t signature_rom_offset;
    uint32_t signature_patch;
    uint32_t mapper_offset;
    uint32_t command_offset;
    uint32_t command_size;
    uint64_t vga_base;
    uint64_t frts_addr;
    uint64_t frts_size;
};

struct nvidia_fwsec_run {
    bool ok;
    const char *problem;
    uint32_t mailbox0;
    uint32_t mailbox1;
    uint32_t cpuctl;
    uint32_t frts_error;
    uint32_t wpr2_lo;
    uint32_t wpr2_hi;
    uint32_t frts_error_before;
};

void nvidia_walk_rom(const uint8_t *rom, uint32_t len,
                     struct nvidia_rom_layout *out);
struct nvidia_fwsec_info nvidia_find_fwsec(const uint8_t *rom, uint32_t len,
                                           const struct nvidia_rom_layout *layout);
uint32_t nvidia_fuse_version_of(uint32_t fuse);
struct nvidia_fwsec_plan nvidia_plan_fwsec(const uint8_t *rom, uint32_t len,
                                           const struct nvidia_fwsec_info *f,
                                           uint32_t fuse, uint64_t vidmem_bytes,
                                           uint64_t vga_base);
void nvidia_build_fwsec_image(const uint8_t *rom,
                              const struct nvidia_fwsec_info *f,
                              const struct nvidia_fwsec_plan *p, uint8_t *out);
const char *nvidia_image_type_name(uint8_t type);
uint32_t nvidia_read_vbios_ex(const struct nvidia_card *card, uint8_t *buf,
                              uint32_t cap, struct nvidia_rom_layout *layout);

struct nvidia_bin_info {
    bool ok;
    uint32_t header_offset;
    uint32_t data_offset;
    uint32_t data_size;
};

struct nvidia_booter_info {
    const char *problem;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t patch_location;
    uint32_t pkc_data_offset;
    uint32_t signature_offset;
    uint32_t signature_size;
    uint32_t signature_count;
    uint32_t fuse_version;
    uint32_t engine_mask;
    uint32_t ucode_id;
    uint32_t nmem_offset;
    uint32_t nmem_size;
    uint32_t imem_offset;
    uint32_t imem_size;
    uint32_t dmem_offset;
    uint32_t dmem_size;
};

struct nvidia_riscv_info {
    const char *problem;
    uint32_t app_version;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t manifest_offset;
    uint32_t manifest_size;
    uint32_t monitor_code_offset;
    uint32_t monitor_code_size;
    uint32_t monitor_data_offset;
    uint32_t monitor_data_size;
};

struct nvidia_elf_section {
    bool found;
    uint64_t offset;
    uint64_t size;
};

struct nvidia_bin_info nvidia_parse_bin(const uint8_t *d, uint64_t len);
struct nvidia_booter_info nvidia_parse_booter(const uint8_t *d, uint64_t len);
int nvidia_booter_signature_index(const struct nvidia_booter_info *b,
                                  uint32_t fuse_version);
struct nvidia_riscv_info nvidia_parse_bootloader(const uint8_t *d, uint64_t len);
bool nvidia_find_elf_section(const uint8_t *d, uint64_t len, const char *name,
                             struct nvidia_elf_section *out);
bool nvidia_fw_read_at(int fd, uint64_t off, void *buf, uint64_t len);
bool nvidia_find_elf_section_fd(int fd, uint64_t len, const char *name,
                                struct nvidia_elf_section *out);
int nvidia_fw_open(const char *relpath);
uint8_t *nvidia_fw_load(const char *relpath, uint64_t *size_out);
bool nvidia_fw_present(const char *relpath);
void nvidia_fw_free(uint8_t *p);

struct nvidia_falcon {
    uint64_t bar0;
    uint32_t base;
};

struct nvidia_falcon_load {
    uint64_t phys;
    uint32_t nmem_src;
    uint32_t nmem_dst;
    uint32_t nmem_size;
    uint32_t imem_src;
    uint32_t imem_dst;
    uint32_t imem_size;
    uint32_t dmem_src;
    uint32_t dmem_dst;
    uint32_t dmem_size;
    bool dmem_secure;
    uint32_t pkc_offset;
    uint32_t engine_mask;
    uint32_t ucode_id;
    uint32_t boot_vec;
};

typedef bool (*nvidia_done_fn)(void *ctx);
bool nvidia_wait_ms(int ms, nvidia_done_fn done, void *ctx);
uint64_t nvidia_now_ms(void);
void *nvidia_vram_map(const struct nvidia_card *card, uint64_t offset,
                      uint64_t size, bool wc);
void nvidia_pci_enable_bus_master(const struct nvidia_card *card);

#define NVIDIA_FALCON_GSP_BASE  0x110000u
#define NVIDIA_FALCON_SEC2_BASE 0x840000u
#define NVIDIA_FALCON_MAILBOX0  0x40u
#define NVIDIA_FALCON_MAILBOX1  0x44u
#define NVIDIA_FALCON_OS        0x80u
#define NVIDIA_FALCON_CPUCTL    0x100u

bool nvidia_falcon_reset(const struct nvidia_falcon *f);
void nvidia_falcon_dma_reset(const struct nvidia_falcon *f);
bool nvidia_falcon_load(const struct nvidia_falcon *f,
                        const struct nvidia_falcon_load *load);
void nvidia_falcon_mailboxes(const struct nvidia_falcon *f, uint32_t m0,
                             uint32_t m1);
void nvidia_falcon_start(const struct nvidia_falcon *f);
bool nvidia_falcon_wait_halt(const struct nvidia_falcon *f, int ms);
struct nvidia_fwsec_run nvidia_run_fwsec(const struct nvidia_card *card,
                                         const struct nvidia_fwsec_info *f,
                                         const struct nvidia_fwsec_plan *plan,
                                         const uint8_t *image,
                                         nvidia_log_fn log);

struct nvidia_fb_range {
    uint64_t start;
    uint64_t end;
};

struct nvidia_fb_layout {
    uint64_t fb_size;
    struct nvidia_fb_range vga;
    struct nvidia_fb_range frts;
    struct nvidia_fb_range boot;
    struct nvidia_fb_range elf;
    struct nvidia_fb_range wpr_heap;
    struct nvidia_fb_range wpr2;
    struct nvidia_fb_range non_wpr_heap;
    uint64_t wpr_end;
};

struct nvidia_radix3_sizes {
    uint64_t data_pages;
    uint64_t level2_pages;
    uint64_t level1_pages;
};

struct nvidia_wpr_meta_params {
    uint64_t radix3_phys;
    uint64_t firmware_size;
    uint64_t bootloader_phys;
    uint64_t bootloader_size;
    uint64_t code_offset;
    uint64_t data_offset;
    uint64_t manifest_offset;
    uint64_t signature_phys;
    uint64_t signature_size;
};

uint64_t nvidia_fb_range_size(const struct nvidia_fb_range *r);
uint64_t nvidia_wpr_heap_size(uint64_t fb_size);
struct nvidia_fb_layout nvidia_compute_fb_layout(uint64_t fb_size,
                                                 uint64_t vga_base,
                                                 uint64_t bootloader_size,
                                                 uint64_t firmware_size);
struct nvidia_radix3_sizes nvidia_radix3_sizes(uint64_t firmware_size);
void nvidia_build_wpr_meta(uint8_t *out,
                           const struct nvidia_wpr_meta_params *p,
                           const struct nvidia_fb_layout *l);

struct nvidia_gsp_run {
    bool ok;
    const char *problem;
    char name[64];
    uint32_t sec2_mailbox0;
    uint32_t sec2_mailbox1;
    uint32_t gsp_mailbox0;
    uint32_t riscv_cpuctl;
    uint32_t boot_stage3;
    uint32_t messages;
};

struct nvidia_gsp_logs {
    const uint8_t *init;
    const uint8_t *intr;
    const uint8_t *rm;
    uint64_t size;
};

struct nvidia_gsp_handles {
    uint32_t client;
    uint32_t device;
    uint32_t subdevice;
};

struct nvidia_gsp_rc_event {
    bool seen;
    uint32_t count;
    uint32_t engine;
    uint32_t chid;
    uint32_t level;
    uint32_t type;
    uint32_t fault_type;
    uint64_t fault_addr;
};

#define NVIDIA_MAX_TMDS_HZ 340000000u

#define NV_RM_CLIENT    0xC1D00001u
#define NV_RM_DEVICE    0xDE1D0000u
#define NV_RM_SUBDEVICE 0x5D1D0000u
#define NV_RM_DISP      0x00730000u

int nvidia_dp_sleep_monitors(const struct nvidia_card *card,
                             const uint32_t *ids, int n, nvidia_log_fn log);
int nvidia_dp_wake_slept(const struct nvidia_card *card, nvidia_log_fn log);
bool nvidia_dp_ddc_brightness(const struct nvidia_card *card,
                              uint32_t display_id, int percent,
                              nvidia_log_fn log);

struct nvidia_display_timing {
    bool valid;
    bool hsync_negative;
    bool vsync_negative;
    uint32_t hz;
    uint32_t width;
    uint32_t height;
    uint32_t h_blank;
    uint32_t h_front;
    uint32_t h_sync;
    uint32_t v_blank;
    uint32_t v_front;
    uint32_t v_sync;
};

struct nvidia_edid_info {
    bool valid;
    char name[14];
    uint32_t width;
    uint32_t height;
    uint32_t width_mm;
    uint32_t height_mm;
    struct nvidia_display_timing timing;
};

struct nvidia_display_timing nvidia_parse_edid_timing(const uint8_t *b);
struct nvidia_display_timing nvidia_reduced_timing60(uint32_t width,
                                                     uint32_t height);
uint32_t nvidia_dp_max_pixel_hz(uint32_t lanes, uint32_t bw);
struct nvidia_display_timing nvidia_pick_timing(const uint8_t *edid,
                                                uint32_t max_hz);
const char *nvidia_dark_problem(bool connected, int head, bool edid_read,
                                bool timing_valid);
struct nvidia_edid_info nvidia_parse_edid(const uint8_t *d, uint32_t size,
                                          uint32_t max_hz);

#define NVIDIA_GSP_MAX_OUTPUTS 8

struct nvidia_gsp_output {
    uint32_t display_id;
    uint32_t protocol;
    uint32_t connector;
    uint32_t width;
    uint32_t height;
    uint32_t width_mm;
    uint32_t height_mm;
    bool connected;
    bool lit_by_vbios;
    bool edid_read;
    bool display_port;
    int head;
    uint32_t max_hz;
    char name[14];
    struct nvidia_display_timing timing;
};

struct nvidia_gsp_display {
    const char *problem;
    uint32_t heads;
    uint32_t head_mask;
    uint32_t supported;
    uint32_t connected;
    int count;
    struct nvidia_gsp_output outputs[NVIDIA_GSP_MAX_OUTPUTS];
};

struct nvidia_second_screen {
    bool ok;
    const char *problem;
    uint32_t width;
    uint32_t height;
    bool cold; /* головка 0 была тёмной: внешний выход зажжён на ней */
};

#define NVIDIA_FIFO_ENGINE_DATA 16
#define NVIDIA_FIFO_MAX_PBDMA   2
#define NVIDIA_FIFO_NAME_LEN    16

struct nvidia_fifo_engine {
    char name[NVIDIA_FIFO_NAME_LEN + 1];
    uint32_t data[NVIDIA_FIFO_ENGINE_DATA];
    uint32_t pbdma[NVIDIA_FIFO_MAX_PBDMA];
    uint32_t pbdmas;
};

struct nvidia_fifo_page {
    int count;
    bool more;
    uint32_t next;
};

struct nvidia_fifo_page nvidia_fifo_parse_page(const uint8_t *params,
                                               uint32_t size, uint32_t base,
                                               struct nvidia_fifo_engine *out,
                                               int cap);

struct nvidia_chan_test {
    bool ok;
    const char *problem;
    uint32_t chid;
    uint32_t runlist;
    uint32_t gp_get;
    uint32_t sem_sys;
    uint32_t sem_vram;
    uint32_t ms;
};

struct nvidia_ce_test {
    bool ok;
    const char *problem;
    uint32_t cpu_ms;
    uint32_t ce_ms;
    uint32_t cpu_mbs;
    uint32_t ce_mbs;
};

const char *nvidia_gsp_prepare(const struct nvidia_card *card, const uint8_t *gsp_buf,
                               uint64_t gsp_size, const uint8_t *booter,
                               uint64_t booter_size,
                               const uint8_t *bootloader,
                               uint64_t bootloader_size,
                               const struct nvidia_fb_layout *layout);
bool nvidia_gsp_already_running(const struct nvidia_card *card);
void nvidia_gsp_early_setup(const struct nvidia_card *card);
struct nvidia_gsp_run nvidia_gsp_boot(const struct nvidia_card *card,
                                      nvidia_log_fn log);
void nvidia_gsp_watch(nvidia_log_fn log);
void nvidia_gsp_display_probe(const struct nvidia_card *card, nvidia_log_fn log,
                              const char *stage);
struct nvidia_gsp_handles nvidia_gsp_internal_handles(void);
struct nvidia_gsp_rc_event nvidia_gsp_last_rc(void);
void nvidia_gsp_restore_bar1(const struct nvidia_card *card, nvidia_log_fn log);
void nvidia_gsp_log_value(nvidia_log_fn log, const char *text, uint64_t value);
void nvidia_gsp_keep_draining(void);
void nvidia_gsp_drain_messages(nvidia_log_fn log);
const char *nvidia_gsp_rm_alloc(const struct nvidia_card *card, uint32_t parent,
                                uint32_t object, uint32_t cls,
                                const uint8_t *params, uint32_t size,
                                nvidia_log_fn log);
const char *nvidia_gsp_rm_control(const struct nvidia_card *card,
                                  uint32_t client, uint32_t object,
                                  uint32_t command, uint8_t *params,
                                  uint32_t size, uint32_t *status_out,
                                  nvidia_log_fn log);
const char *nvidia_gsp_rm_free(const struct nvidia_card *card, uint32_t object,
                               nvidia_log_fn log);
int nvidia_gsp_engines(const struct nvidia_card *card,
                       struct nvidia_fifo_engine *out, int cap,
                       const char **problem, nvidia_log_fn log);
struct nvidia_gsp_display nvidia_gsp_display(const struct nvidia_card *card,
                                             nvidia_log_fn log);
struct nvidia_gsp_logs nvidia_gsp_logs(void);
void nvidia_gsp_autoboot_thread(void *arg);
const char *nvidia_gsp_bring_up(const struct nvidia_card *card,
                                nvidia_log_fn log);
bool nvidia_gsp_booted(void);

struct nvidia_second_screen nvidia_gsp_second_screen(
    const struct nvidia_card *card, nvidia_log_fn log);
const char *nvidia_disp_cursor_enable(nvidia_log_fn log);
const char *nvidia_disp_apply_mode(const struct nvidia_card *card, int head,
                                   const struct nvidia_display_timing *timing,
                                   nvidia_log_fn log);
const char *nvidia_disp_prepare_memory(const struct nvidia_card *card,
                                       nvidia_log_fn log);
void nvidia_disp_flip(int head, int buffer);
bool nvidia_disp_flip_done(int head);
bool nvidia_disp_plane_show(int head, const uint32_t *pixels, uint32_t width,
                            uint32_t height, uint32_t stride,
                            uint32_t out_width, uint32_t out_height, int x,
                            int y);
void nvidia_disp_plane_hide(int head);
void nvidia_disp_cursor_image(int head, const uint32_t *pixels);
void nvidia_disp_cursor_point(int head, int x, int y);
int nvidia_disp_head_milli_hz(const struct nvidia_card *card, int head);
bool nvidia_disp_lit(void);
/* Холодный запуск: головка 0 была тёмной, внешний выход зажжён на ней;
   панель при этом несёт другая карта (Intel/GOP) и не вытесняется. */
bool nvidia_disp_cold(void);
/* Второй экран (головка 1) для CardBlit: VRAM-окно, размер растра; ноль,
   если второй экран не зажёгся. */
volatile uint8_t *nvidia_second_fb(uint32_t *w_out, uint32_t *h_out);
/* Первый экран (головка 0): кадр NV_VRAM_FIRST для CardBlit-презента WM. */
volatile uint8_t *nvidia_first_fb(uint32_t *w_out, uint32_t *h_out);

struct nvidia_chan_test nvidia_gsp_channel_test(const struct nvidia_card *card,
                                                nvidia_log_fn log);
struct nvidia_ce_test nvidia_gsp_copy_test(const struct nvidia_card *card,
                                           nvidia_log_fn log);
const char *nvidia_ce_set_present(bool on);
bool nvidia_ce_present_on(void);
void nvidia_ce_register_frame(volatile uint8_t *virt, uint64_t vram,
                              uint64_t bytes);
bool nvidia_ce_blit(volatile uint8_t *dst, uint32_t dst_pitch, uint64_t src_phys,
                    uint32_t src_pitch, uint32_t row_bytes, uint32_t rows);

void nvidia_gsp_register_drm_display(const struct nvidia_card *card,
                                     const struct nvidia_gsp_display *display);
struct drm_fb *nvidia_register_vram_fb(struct drm_device *dev, uint32_t w,
                                       uint32_t h, uint32_t pitch,
                                       uint64_t vram_offset, bool wc,
                                       bool primary);

#endif
