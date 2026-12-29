#ifndef DRM_H
#define DRM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define DRM_MAX_CONNECTORS  4
#define DRM_MAX_CRTCS       2
#define DRM_MAX_FBS         16
#define DRM_MAX_MODES       16
#define DRM_NAME_MAX        32

struct drm_mode_info {
    uint32_t width;
    uint32_t height;
    uint32_t refresh;
    uint32_t hdisplay;
    uint32_t hsync_start;
    uint32_t hsync_end;
    uint32_t htotal;
    uint32_t vdisplay;
    uint32_t vsync_start;
    uint32_t vsync_end;
    uint32_t vtotal;
    uint32_t clock;
    uint32_t flags;
};

struct drm_connector_info {
    char name[16];
    bool connected;
    uint32_t crtc_mask;
    int preferred_mode;
    int mode_count;
    struct drm_mode_info modes[DRM_MAX_MODES];
};

struct drm_crtc_info {
    bool enabled;
    uint32_t fb_id;
    struct drm_mode_info mode;
};

struct drm_fb {
    uint32_t id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint64_t phys;
    void *virt;
    uint64_t size;
    bool is_primary;
    bool device_backed;
    struct drm_fb *next;
};

struct drm_device;

struct drm_driver_ops {
    int (*set_mode)(struct drm_device *dev, int crtc,
                    const struct drm_mode_info *mode);
    int (*cleanup)(struct drm_device *dev);
};

struct drm_device {
    char name[DRM_NAME_MAX];
    int index;
    struct drm_connector_info connectors[DRM_MAX_CONNECTORS];
    int connector_count;
    struct drm_crtc_info crtcs[DRM_MAX_CRTCS];
    int crtc_count;
    struct drm_fb *fbs;
    uint32_t next_fb_id;
    const struct drm_driver_ops *ops;
    void *driver_data;
    struct drm_device *next;
};

struct drm_device_info {
    char driver[DRM_NAME_MAX];
    uint32_t connector_count;
    uint32_t crtc_count;
    uint32_t fb_count;
    uint32_t fb_width;
    uint32_t fb_height;
    uint32_t fb_pitch;
    uint32_t fb_bpp;
    uint64_t fb_phys;
};

struct drm_connector_req {
    uint32_t index;
    struct drm_connector_info info;
};

struct drm_mode_req {
    uint32_t crtc;
    struct drm_mode_info mode;
};

struct drm_create_fb_req {
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t flags;
    uint32_t fb_id;
    uint64_t phys;
    uint32_t pitch;
};

struct drm_destroy_fb_req {
    uint32_t fb_id;
};

struct drm_set_crtc_req {
    uint32_t crtc;
    uint32_t fb_id;
};

struct drm_get_fb_req {
    uint32_t fb_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint64_t phys;
};

struct fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint64_t phys;
    uint64_t size;
};

#define DRM_IOCTL_GET_DEVICE_INFO  0x6400
#define DRM_IOCTL_GET_CONNECTOR    0x6401
#define DRM_IOCTL_SET_MODE         0x6402
#define DRM_IOCTL_CREATE_FB        0x6403
#define DRM_IOCTL_DESTROY_FB       0x6404
#define DRM_IOCTL_SET_CRTC         0x6405
#define DRM_IOCTL_GET_FB           0x6406
#define FBIOGET_INFO               0x4600

void drm_init(void);
struct drm_device *drm_register_device(const char *name,
                                       const struct drm_driver_ops *ops);
void drm_unregister_device(struct drm_device *dev);
struct drm_device *drm_get_device(int index);
int drm_device_count(void);
int drm_add_connector(struct drm_device *dev, const char *name, bool connected);
int drm_add_mode(struct drm_device *dev, int connector,
                 const struct drm_mode_info *mode);
int drm_add_crtc(struct drm_device *dev);
struct drm_fb *drm_fb_create(struct drm_device *dev, uint32_t w, uint32_t h,
                             uint32_t bpp);
struct drm_fb *drm_fb_create_device(struct drm_device *dev, uint32_t w,
                                    uint32_t h, uint32_t bpp, uint32_t pitch,
                                    uint64_t phys, void *virt, bool primary);
int drm_fb_destroy(struct drm_device *dev, uint32_t fb_id);
struct drm_fb *drm_fb_get(struct drm_device *dev, uint32_t fb_id);
struct drm_fb *drm_primary_fb(struct drm_device *dev);
int drm_set_crtc(struct drm_device *dev, int crtc, uint32_t fb_id);
int drm_ioctl_kernel(struct drm_device *dev, uint64_t cmd, void *karg);
int drm_register_simplefb(void);

#endif
