#include <drm/drm.h>
#include <mm/malloc.h>
#include <mm/pmm.h>
#include <memory.h>
#include <string.h>
#include <errno.h>
#include <klog.h>
#include <limine.h>

extern struct limine_framebuffer *boot_framebuffer(void);

static struct drm_device *g_devices;
static int g_device_count;
static int g_next_index;

static bool g_initialized;

void drm_init(void)
{
    if (g_initialized)
        return; /* повторный вызов не должен терять зарегистрированные устройства */
    g_initialized = true;
    g_devices = NULL;
    g_device_count = 0;
    g_next_index = 0;
}

struct drm_device *drm_register_device(const char *name,
                                       const struct drm_driver_ops *ops)
{
    struct drm_device *dev =
        (struct drm_device *)calloc(1, sizeof(*dev));
    if (!dev)
        return NULL;
    strncpy(dev->name, name ? name : "drm", sizeof(dev->name) - 1);
    dev->index = g_next_index++;
    dev->ops = ops;
    dev->next_fb_id = 1;
    dev->next = g_devices;
    g_devices = dev;
    g_device_count++;
    klog_loginfo("[drm] registered device %d: %s\n\r", dev->index, dev->name);
    return dev;
}

void drm_unregister_device(struct drm_device *dev)
{
    if (!dev)
        return;
    struct drm_device **pp = &g_devices;
    while (*pp && *pp != dev)
        pp = &(*pp)->next;
    if (*pp == dev) {
        *pp = dev->next;
        if (g_device_count > 0)
            g_device_count--;
    }
    struct drm_fb *fb = dev->fbs;
    while (fb) {
        struct drm_fb *next = fb->next;
        if (!fb->device_backed && fb->phys) {
            uint64_t pages = (fb->size + PAGE_SIZE - 1) / PAGE_SIZE;
            pmm_free((void *)(uintptr_t)fb->phys, (size_t)pages);
        }
        free(fb);
        fb = next;
    }
    free(dev);
}

struct drm_device *drm_get_device(int index)
{
    for (struct drm_device *d = g_devices; d; d = d->next) {
        if (d->index == index)
            return d;
    }
    return NULL;
}

int drm_device_count(void)
{
    return g_device_count;
}

int drm_add_connector(struct drm_device *dev, const char *name, bool connected)
{
    if (!dev || dev->connector_count >= DRM_MAX_CONNECTORS)
        return -ENOSPC;
    int i = dev->connector_count++;
    struct drm_connector_info *c = &dev->connectors[i];
    memset(c, 0, sizeof(*c));
    strncpy(c->name, name ? name : "", sizeof(c->name) - 1);
    c->connected = connected;
    c->crtc_mask = (dev->crtc_count > 0) ? 1u : 0;
    c->preferred_mode = -1;
    return i;
}

int drm_add_mode(struct drm_device *dev, int connector,
                 const struct drm_mode_info *mode)
{
    if (!dev || !mode || connector < 0 ||
        connector >= dev->connector_count)
        return -EINVAL;
    struct drm_connector_info *c = &dev->connectors[connector];
    if (c->mode_count >= DRM_MAX_MODES)
        return -ENOSPC;
    int i = c->mode_count++;
    c->modes[i] = *mode;
    if (c->preferred_mode < 0)
        c->preferred_mode = i;
    return i;
}

int drm_add_crtc(struct drm_device *dev)
{
    if (!dev || dev->crtc_count >= DRM_MAX_CRTCS)
        return -ENOSPC;
    int i = dev->crtc_count++;
    memset(&dev->crtcs[i], 0, sizeof(dev->crtcs[i]));
    return i;
}

static uint32_t fb_pitch_for(uint32_t w, uint32_t bpp)
{
    uint32_t pitch = (w * bpp + 31) / 32 * 4;
    pitch = (pitch + 63) & ~63u;
    return pitch;
}

struct drm_fb *drm_fb_create(struct drm_device *dev, uint32_t w, uint32_t h,
                             uint32_t bpp)
{
    if (!dev || w == 0 || h == 0 || (bpp != 32 && bpp != 24 && bpp != 16))
        return NULL;
    struct drm_fb *fb = (struct drm_fb *)calloc(1, sizeof(*fb));
    if (!fb)
        return NULL;
    fb->pitch = fb_pitch_for(w, bpp);
    fb->width = w;
    fb->height = h;
    fb->bpp = bpp;
    fb->size = (uint64_t)fb->pitch * h;
    uint64_t pages = (fb->size + PAGE_SIZE - 1) / PAGE_SIZE;
    void *mem = pmm_alloc((size_t)pages);
    if (!mem) {
        free(fb);
        return NULL;
    }
    uint64_t phys = (uint64_t)(uintptr_t)mem;
    fb->phys = phys;
    fb->virt = (void *)(uintptr_t)(phys + pmm_get_hhdmoffset());
    memset(fb->virt, 0, fb->size);
    fb->id = dev->next_fb_id++;
    fb->next = dev->fbs;
    dev->fbs = fb;
    return fb;
}

struct drm_fb *drm_fb_create_device(struct drm_device *dev, uint32_t w,
                                    uint32_t h, uint32_t bpp, uint32_t pitch,
                                    uint64_t phys, void *virt, bool primary)
{
    if (!dev || w == 0 || h == 0 || pitch == 0 || !virt)
        return NULL;
    struct drm_fb *fb = (struct drm_fb *)calloc(1, sizeof(*fb));
    if (!fb)
        return NULL;
    fb->width = w;
    fb->height = h;
    fb->bpp = bpp;
    fb->pitch = pitch;
    fb->size = (uint64_t)pitch * h;
    fb->phys = phys;
    fb->virt = virt;
    fb->is_primary = primary;
    fb->device_backed = true;
    fb->id = dev->next_fb_id++;
    fb->next = dev->fbs;
    dev->fbs = fb;
    return fb;
}

int drm_fb_destroy(struct drm_device *dev, uint32_t fb_id)
{
    if (!dev)
        return -EINVAL;
    struct drm_fb **pp = &dev->fbs;
    while (*pp) {
        struct drm_fb *fb = *pp;
        if (fb->id == fb_id) {
            if (fb->is_primary || fb->device_backed)
                return -EINVAL;
            *pp = fb->next;
            uint64_t pages = (fb->size + PAGE_SIZE - 1) / PAGE_SIZE;
            pmm_free((void *)(uintptr_t)fb->phys, (size_t)pages);
            free(fb);
            return 0;
        }
        pp = &fb->next;
    }
    return -ENOENT;
}

struct drm_fb *drm_fb_get(struct drm_device *dev, uint32_t fb_id)
{
    if (!dev)
        return NULL;
    for (struct drm_fb *fb = dev->fbs; fb; fb = fb->next) {
        if (fb->id == fb_id)
            return fb;
    }
    return NULL;
}

struct drm_fb *drm_primary_fb(struct drm_device *dev)
{
    if (!dev)
        return NULL;
    for (struct drm_fb *fb = dev->fbs; fb; fb = fb->next) {
        if (fb->is_primary)
            return fb;
    }
    return dev->fbs;
}

int drm_set_crtc(struct drm_device *dev, int crtc, uint32_t fb_id)
{
    if (!dev || crtc < 0 || crtc >= dev->crtc_count)
        return -EINVAL;
    struct drm_fb *fb = drm_fb_get(dev, fb_id);
    if (!fb)
        return -ENOENT;
    struct drm_crtc_info *c = &dev->crtcs[crtc];
    c->fb_id = fb_id;
    c->enabled = true;
    memset(&c->mode, 0, sizeof(c->mode));
    c->mode.width = fb->width;
    c->mode.height = fb->height;
    return 0;
}

static int drm_set_mode(struct drm_device *dev, int crtc,
                        const struct drm_mode_info *mode)
{
    if (!dev || crtc < 0 || crtc >= dev->crtc_count || !mode)
        return -EINVAL;
    dev->crtcs[crtc].mode = *mode;
    dev->crtcs[crtc].enabled = true;
    if (dev->ops && dev->ops->set_mode)
        return dev->ops->set_mode(dev, crtc, mode);
    return 0;
}

int drm_ioctl_kernel(struct drm_device *dev, uint64_t cmd, void *karg)
{
    if (!dev || !karg)
        return -EINVAL;
    switch (cmd) {
    case DRM_IOCTL_GET_DEVICE_INFO: {
        struct drm_device_info *info = (struct drm_device_info *)karg;
        struct drm_fb *fb = drm_primary_fb(dev);
        memset(info, 0, sizeof(*info));
        strncpy(info->driver, dev->name, sizeof(info->driver) - 1);
        info->connector_count = (uint32_t)dev->connector_count;
        info->crtc_count = (uint32_t)dev->crtc_count;
        uint32_t n = 0;
        for (struct drm_fb *f = dev->fbs; f; f = f->next)
            n++;
        info->fb_count = n;
        if (fb) {
            info->fb_width = fb->width;
            info->fb_height = fb->height;
            info->fb_pitch = fb->pitch;
            info->fb_bpp = fb->bpp;
            info->fb_phys = fb->phys;
        }
        return 0;
    }
    case DRM_IOCTL_GET_CONNECTOR: {
        struct drm_connector_req *req = (struct drm_connector_req *)karg;
        if (req->index >= (uint32_t)dev->connector_count)
            return -ENOENT;
        req->info = dev->connectors[req->index];
        return 0;
    }
    case DRM_IOCTL_SET_MODE: {
        struct drm_mode_req *req = (struct drm_mode_req *)karg;
        return drm_set_mode(dev, (int)req->crtc, &req->mode);
    }
    case DRM_IOCTL_CREATE_FB: {
        struct drm_create_fb_req *req = (struct drm_create_fb_req *)karg;
        struct drm_fb *fb = drm_fb_create(dev, req->width, req->height,
                                          req->bpp);
        if (!fb)
            return -ENOMEM;
        req->fb_id = fb->id;
        req->phys = fb->phys;
        req->pitch = fb->pitch;
        return 0;
    }
    case DRM_IOCTL_DESTROY_FB: {
        struct drm_destroy_fb_req *req = (struct drm_destroy_fb_req *)karg;
        return drm_fb_destroy(dev, req->fb_id);
    }
    case DRM_IOCTL_SET_CRTC: {
        struct drm_set_crtc_req *req = (struct drm_set_crtc_req *)karg;
        return drm_set_crtc(dev, (int)req->crtc, req->fb_id);
    }
    case DRM_IOCTL_GET_FB: {
        struct drm_get_fb_req *req = (struct drm_get_fb_req *)karg;
        struct drm_fb *fb = drm_fb_get(dev, req->fb_id);
        if (!fb)
            return -ENOENT;
        req->width = fb->width;
        req->height = fb->height;
        req->pitch = fb->pitch;
        req->bpp = fb->bpp;
        req->phys = fb->phys;
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

static int simplefb_set_mode(struct drm_device *dev, int crtc,
                             const struct drm_mode_info *mode)
{
    (void)dev;
    (void)crtc;
    (void)mode;
    return 0;
}

static const struct drm_driver_ops simplefb_ops = {
    .set_mode = simplefb_set_mode,
    .cleanup = NULL,
};

int drm_register_simplefb(void)
{
    struct limine_framebuffer *lfb = boot_framebuffer();
    if (!lfb || !lfb->address)
        return -ENODEV;
    struct drm_device *dev = drm_register_device("simplefb", &simplefb_ops);
    if (!dev)
        return -ENOMEM;
    struct drm_fb *fb = (struct drm_fb *)calloc(1, sizeof(*fb));
    if (!fb)
        return -ENOMEM;
    fb->id = dev->next_fb_id++;
    fb->width = (uint32_t)lfb->width;
    fb->height = (uint32_t)lfb->height;
    fb->pitch = (uint32_t)lfb->pitch;
    fb->bpp = lfb->bpp;
    fb->phys = (uint64_t)(uintptr_t)lfb->address;
    fb->virt = lfb->address;
    fb->size = (uint64_t)fb->pitch * fb->height;
    fb->is_primary = true;
    fb->device_backed = true;
    fb->next = dev->fbs;
    dev->fbs = fb;
    int crtc = drm_add_crtc(dev);
    struct drm_mode_info mode;
    memset(&mode, 0, sizeof(mode));
    mode.width = fb->width;
    mode.height = fb->height;
    mode.hdisplay = fb->width;
    mode.vdisplay = fb->height;
    mode.htotal = fb->width;
    mode.vtotal = fb->height;
    int conn = drm_add_connector(dev, "FB0", true);
    if (conn >= 0) {
        dev->connectors[conn].crtc_mask = 1u;
        drm_add_mode(dev, conn, &mode);
    }
    if (crtc >= 0)
        drm_set_crtc(dev, crtc, fb->id);
    klog_loginfo("[drm] simplefb %ux%u@%u pitch=%u phys=0x%llx\n\r",
                 fb->width, fb->height, fb->bpp, fb->pitch,
                 (unsigned long long)fb->phys);
    return 0;
}
