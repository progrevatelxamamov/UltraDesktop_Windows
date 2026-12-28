#include <stdint.h>
#include <stb.h>

void klog_loginfo(const char *fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    int len = stbsp_vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    uint64_t adc = get_avalible_display_count();
    for (uint64_t i = 0; i < adc; i++) {
        kprintf(i, "[KLOG] ");
        kprintf(i, buf);
    }
}