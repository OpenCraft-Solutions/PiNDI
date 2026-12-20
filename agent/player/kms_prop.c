/* KMS object properties. */
#include "kms_prop.h"
#include "buffer.h"

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

uint32_t prop_id(uint32_t obj, uint32_t type, const char *name)
{
    uint32_t id = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, obj, type);
    for (uint32_t k = 0; props && k < props->count_props && !id; k++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[k]);
        if (p && !strcmp(p->name, name))
            id = p->prop_id;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

/* The value of enum property name's entry val_name (0 if there is none). */
uint64_t prop_enum(uint32_t obj, uint32_t type, const char *name, const char *val_name)
{
    uint64_t val = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, obj, type);
    for (uint32_t k = 0; props && k < props->count_props; k++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[k]);
        if (p && !strcmp(p->name, name))
            for (int e = 0; e < p->count_enums; e++)
                if (!strcmp(p->enums[e].name, val_name))
                    val = p->enums[e].value;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return val;
}

uint64_t prop_value(uint32_t obj, uint32_t type, const char *name)
{
    uint64_t val = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(drm_fd, obj, type);
    for (uint32_t k = 0; props && k < props->count_props; k++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[k]);
        if (p && !strcmp(p->name, name))
            val = props->prop_values[k];
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return val;
}
