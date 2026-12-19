#pragma once
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <drm.h>
#include <drm_fourcc.h>
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PindiOsd {
    int fd;
    uint32_t crtc;
    uint32_t plane;
    uint32_t zpos_property;
    uint64_t zpos_original;
    uint32_t handle;
    uint32_t fb;
    uint32_t pitch;
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t x;
    uint32_t y;
    void* map;
    uint64_t shown_at_ns;
    uint64_t duration_ns;
    int visible;
    int zpos_changed;
} PindiOsd;

static const uint8_t pindi_osd_font[][7] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /*  */
    {0x04,0x04,0x04,0x04,0x04,0x00,0x04}, /* ! */
    {0x0a,0x0a,0x04,0x00,0x00,0x00,0x00}, /* " */
    {0x0a,0x1f,0x0a,0x0a,0x1f,0x0a,0x00}, /* # */
    {0x0e,0x15,0x14,0x0e,0x05,0x15,0x0e}, /* $ */
    {0x19,0x1a,0x02,0x04,0x08,0x0b,0x13}, /* % */
    {0x0c,0x12,0x14,0x08,0x15,0x12,0x0d}, /* & */
    {0x04,0x04,0x08,0x00,0x00,0x00,0x00}, /* ' */
    {0x02,0x04,0x08,0x08,0x08,0x04,0x02}, /* ( */
    {0x08,0x04,0x02,0x02,0x02,0x04,0x08}, /* ) */
    {0x00,0x0a,0x04,0x1f,0x04,0x0a,0x00}, /* * */
    {0x00,0x04,0x04,0x1f,0x04,0x04,0x00}, /* + */
    {0x00,0x00,0x00,0x00,0x04,0x04,0x08}, /* , */
    {0x00,0x00,0x00,0x1f,0x00,0x00,0x00}, /* - */
    {0x00,0x00,0x00,0x00,0x00,0x06,0x06}, /* . */
    {0x01,0x02,0x02,0x04,0x08,0x08,0x10}, /* / */
    {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, /* 0 */
    {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}, /* 1 */
    {0x0e,0x11,0x01,0x02,0x04,0x08,0x1f}, /* 2 */
    {0x1f,0x02,0x04,0x02,0x01,0x11,0x0e}, /* 3 */
    {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, /* 4 */
    {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}, /* 5 */
    {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, /* 6 */
    {0x1f,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */
    {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, /* 8 */
    {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}, /* 9 */
    {0x00,0x06,0x06,0x00,0x06,0x06,0x00}, /* : */
    {0x00,0x06,0x06,0x00,0x06,0x06,0x01}, /* ; */
    {0x02,0x04,0x08,0x10,0x08,0x04,0x02}, /* < */
    {0x00,0x00,0x1f,0x00,0x1f,0x00,0x00}, /* = */
    {0x08,0x04,0x02,0x01,0x02,0x04,0x08}, /* > */
    {0x0e,0x11,0x01,0x02,0x04,0x00,0x04}, /* ? */
    {0x0e,0x11,0x01,0x0d,0x15,0x15,0x0e}, /* @ */
    {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, /* A */
    {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}, /* B */
    {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, /* C */
    {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c}, /* D */
    {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, /* E */
    {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}, /* F */
    {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, /* G */
    {0x11,0x11,0x11,0x1f,0x11,0x11,0x11}, /* H */
    {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, /* I */
    {0x07,0x02,0x02,0x02,0x02,0x12,0x0c}, /* J */
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* K */
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1f}, /* L */
    {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, /* M */
    {0x11,0x11,0x19,0x15,0x13,0x11,0x11}, /* N */
    {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, /* O */
    {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}, /* P */
    {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, /* Q */
    {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}, /* R */
    {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, /* S */
    {0x1f,0x04,0x04,0x04,0x04,0x04,0x04}, /* T */
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, /* U */
    {0x11,0x11,0x11,0x11,0x11,0x0a,0x04}, /* V */
    {0x11,0x11,0x11,0x15,0x15,0x15,0x0a}, /* W */
    {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}, /* X */
    {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, /* Y */
    {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}, /* Z */
    {0x0e,0x08,0x08,0x08,0x08,0x08,0x0e}, /* [ */
    {0x10,0x08,0x08,0x04,0x02,0x02,0x01}, /* \ */
    {0x0e,0x02,0x02,0x02,0x02,0x02,0x0e}, /* ] */
    {0x04,0x0a,0x11,0x00,0x00,0x00,0x00}, /* ^ */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x1f}, /* _ */
    {0x08,0x04,0x02,0x00,0x00,0x00,0x00}, /* ` */
    {0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f}, /* a */
    {0x10,0x10,0x1e,0x11,0x11,0x11,0x1e}, /* b */
    {0x00,0x00,0x0e,0x11,0x10,0x11,0x0e}, /* c */
    {0x01,0x01,0x0d,0x13,0x11,0x13,0x0d}, /* d */
    {0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e}, /* e */
    {0x06,0x09,0x08,0x1c,0x08,0x08,0x08}, /* f */
    {0x00,0x0f,0x11,0x0f,0x01,0x02,0x0c}, /* g */
    {0x10,0x10,0x1e,0x11,0x11,0x11,0x11}, /* h */
    {0x04,0x00,0x0c,0x04,0x04,0x04,0x0e}, /* i */
    {0x02,0x00,0x06,0x02,0x02,0x12,0x0c}, /* j */
    {0x10,0x10,0x12,0x14,0x18,0x14,0x12}, /* k */
    {0x0c,0x04,0x04,0x04,0x04,0x04,0x0e}, /* l */
    {0x00,0x00,0x1a,0x15,0x15,0x15,0x15}, /* m */
    {0x00,0x00,0x1e,0x11,0x11,0x11,0x11}, /* n */
    {0x00,0x00,0x0e,0x11,0x11,0x11,0x0e}, /* o */
    {0x00,0x00,0x1e,0x11,0x1e,0x10,0x10}, /* p */
    {0x00,0x00,0x0d,0x13,0x0d,0x01,0x01}, /* q */
    {0x00,0x00,0x16,0x19,0x10,0x10,0x10}, /* r */
    {0x00,0x00,0x0f,0x10,0x0e,0x01,0x1e}, /* s */
    {0x08,0x08,0x1e,0x08,0x08,0x09,0x06}, /* t */
    {0x00,0x00,0x11,0x11,0x11,0x13,0x0d}, /* u */
    {0x00,0x00,0x11,0x11,0x11,0x0a,0x04}, /* v */
    {0x00,0x00,0x11,0x11,0x15,0x15,0x0a}, /* w */
    {0x00,0x00,0x11,0x0a,0x04,0x0a,0x11}, /* x */
    {0x00,0x00,0x11,0x11,0x0f,0x01,0x0e}, /* y */
    {0x00,0x00,0x1f,0x02,0x04,0x08,0x1f}, /* z */
    {0x02,0x04,0x04,0x08,0x04,0x04,0x02}, /* { */
    {0x04,0x04,0x04,0x04,0x04,0x04,0x04}, /* | */
    {0x08,0x04,0x04,0x02,0x04,0x04,0x08}, /* } */
    {0x00,0x08,0x15,0x02,0x00,0x00,0x00}, /* ~ */
};

static inline uint64_t pindi_osd_now_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static inline int pindi_osd_plane_type(int fd, uint32_t plane) {
    drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, plane, DRM_MODE_OBJECT_PLANE);
    if (!props) return -1;
    int type = -1;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyPtr prop = drmModeGetProperty(fd, props->props[i]);
        if (!prop) continue;
        if (strcmp(prop->name, "type") == 0)
            type = (int)props->prop_values[i];
        drmModeFreeProperty(prop);
        if (type >= 0) break;
    }
    drmModeFreeObjectProperties(props);
    return type;
}

static inline uint32_t pindi_osd_find_plane(int fd, uint32_t crtc, uint32_t video_plane) {
    drmModeResPtr resources = drmModeGetResources(fd);
    if (!resources) return 0;
    unsigned crtc_index = 0;
    while (crtc_index < (unsigned)resources->count_crtcs && resources->crtcs[crtc_index] != crtc)
        ++crtc_index;
    const int found_crtc = crtc_index < (unsigned)resources->count_crtcs;
    drmModeFreeResources(resources);
    if (!found_crtc || crtc_index >= 32) return 0;

    drmModePlaneResPtr planes = drmModeGetPlaneResources(fd);
    if (!planes) return 0;
    uint32_t result = 0;
    for (uint32_t i = 0; i < planes->count_planes && !result; ++i) {
        drmModePlanePtr plane = drmModeGetPlane(fd, planes->planes[i]);
        if (!plane) continue;
        const int type = pindi_osd_plane_type(fd, plane->plane_id);
        int supports = 0;
        if (plane->plane_id != video_plane && !plane->fb_id && !plane->crtc_id && type == DRM_PLANE_TYPE_OVERLAY &&
            (plane->possible_crtcs & (1u << crtc_index))) {
            for (uint32_t j = 0; j < plane->count_formats; ++j)
                if (plane->formats[j] == DRM_FORMAT_ARGB8888) supports = 1;
        }
        if (supports) result = plane->plane_id;
        drmModeFreePlane(plane);
    }
    drmModeFreePlaneResources(planes);
    return result;
}

static inline void pindi_osd_raise_plane(PindiOsd* osd) {
    drmModeObjectPropertiesPtr props =
        drmModeObjectGetProperties(osd->fd, osd->plane, DRM_MODE_OBJECT_PLANE);
    if (!props) return;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyPtr prop = drmModeGetProperty(osd->fd, props->props[i]);
        if (!prop) continue;
        if (strcmp(prop->name, "zpos") == 0 && (prop->flags & DRM_MODE_PROP_RANGE) &&
            prop->count_values >= 2) {
            osd->zpos_property = prop->prop_id;
            osd->zpos_original = props->prop_values[i];
            if (drmModeObjectSetProperty(osd->fd, osd->plane, DRM_MODE_OBJECT_PLANE,
                                         prop->prop_id, prop->values[1]) == 0)
                osd->zpos_changed = 1;
        }
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
}

static inline size_t pindi_osd_label(unsigned char* label, size_t capacity, const char* text) {
    const unsigned char* input = (const unsigned char*)text;
    size_t count = 0;
    while (*input && count < capacity) {
        const unsigned char first = *input++;
        unsigned char glyph = '?';
        if (first >= ' ' && first <= '~') {
            glyph = first;
        } else if (first >= 0xC2 && first <= 0xF4) {
            unsigned remaining = first <= 0xDF ? 1 : first <= 0xEF ? 2 : 3;
            if (first == 0xC3) {
                switch (*input) {
                    case 0x84: glyph = 0x80; break; /* Ä */
                    case 0x96: glyph = 0x81; break; /* Ö */
                    case 0x9C: glyph = 0x82; break; /* Ü */
                    case 0xA4: glyph = 0x83; break; /* ä */
                    case 0xB6: glyph = 0x84; break; /* ö */
                    case 0xBC: glyph = 0x85; break; /* ü */
                    case 0x9F: glyph = 0x86; break; /* ß */
                }
            }
            while (remaining && (*input & 0xC0) == 0x80) {
                ++input;
                --remaining;
            }
        }
        label[count++] = glyph;
    }
    return count + (*input != 0);
}

static inline const uint8_t* pindi_osd_glyph(unsigned char value) {
    static const uint8_t german[][7] = {
        {10, 0, 14, 17, 31, 17, 17}, {10, 0, 14, 17, 17, 17, 14},
        {10, 0, 17, 17, 17, 17, 14}, {10, 0, 14, 1, 15, 17, 15},
        {10, 0, 14, 17, 17, 17, 14}, {10, 0, 17, 17, 17, 19, 13},
        {12, 18, 18, 20, 18, 18, 22}
    };
    if (value >= 0x80 && value <= 0x86) return german[value - 0x80];
    if (value < ' ' || value > '~') value = '?';
    return pindi_osd_font[value - ' '];
}

static inline void pindi_osd_draw_char(PindiOsd* osd, uint32_t x, uint32_t y,
                                       unsigned char value, unsigned scale) {
    const uint8_t* glyph = pindi_osd_glyph(value);
    uint8_t* pixels = (uint8_t*)osd->map;
    for (unsigned row = 0; row < 7; ++row) {
        for (unsigned column = 0; column < 5; ++column) {
            if (!(glyph[row] & (1u << (4 - column)))) continue;
            for (unsigned sy = 0; sy < scale; ++sy) {
                uint32_t* dst = (uint32_t*)(pixels + (size_t)(y + row * scale + sy) * osd->pitch);
                for (unsigned sx = 0; sx < scale; ++sx)
                    dst[x + column * scale + sx] = 0xFFF5F5F5u;
            }
        }
    }
}

static inline void pindi_osd_reset(PindiOsd* osd) {
    memset(osd, 0, sizeof(*osd));
    osd->fd = -1;
    osd->map = MAP_FAILED;
}

static inline void pindi_osd_release(PindiOsd* osd) {
    if (osd->map != MAP_FAILED && osd->map) munmap(osd->map, osd->size);
    if (osd->fb) drmModeRmFB(osd->fd, osd->fb);
    if (osd->handle) {
        struct drm_mode_destroy_dumb destroy;
        memset(&destroy, 0, sizeof(destroy));
        destroy.handle = osd->handle;
        drmIoctl(osd->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    }
    if (osd->zpos_changed && osd->zpos_property)
        (void)drmModeObjectSetProperty(osd->fd, osd->plane, DRM_MODE_OBJECT_PLANE,
                                       osd->zpos_property, osd->zpos_original);
    pindi_osd_reset(osd);
}

static inline int pindi_osd_unavailable(PindiOsd* osd) {
    const int saved = errno;
    fprintf(stderr, "[osd] source label unavailable; continuing without overlay\n");
    pindi_osd_release(osd);
    errno = saved;
    return 0;
}

static inline int pindi_osd_init(PindiOsd* osd, int fd, uint32_t crtc, uint32_t video_plane,
                                 uint32_t screen_width, uint32_t screen_height,
                                 const char* text) {
    pindi_osd_reset(osd);
    const char* disabled = getenv("PINDI_OSD");
    if ((disabled && strcmp(disabled, "0") == 0) || !text || !*text ||
        !screen_width || !screen_height) return 0;

    unsigned char label[128];
    size_t length = pindi_osd_label(label, sizeof(label), text);
    const uint32_t margin = screen_width >= 1920 ? 32 : 20;
    const uint32_t padding = screen_width >= 1920 ? 18 : 12;
    const uint32_t max_width = screen_width / 2;
    const uint32_t max_text_width = max_width > 2 * padding ? max_width - 2 * padding : 0;
    unsigned scale = screen_height >= 1080 ? 6 : 4;
    while (scale > 1 && length * 6u * scale > max_text_width) --scale;
    const size_t max_chars = max_text_width / (6u * scale);
    if (!max_chars) return 0;
    if (length > sizeof(label) || length > max_chars) {
        length = max_chars < sizeof(label) ? max_chars : sizeof(label);
        if (length <= 3) return 0;
        memset(label + length - 3, '.', 3);
    }

    osd->width = (uint32_t)length * 6u * scale + 2u * padding;
    osd->height = 7u * scale + 2u * padding;
    osd->x = screen_width > osd->width + margin ? screen_width - osd->width - margin : 0;
    osd->y = screen_height > osd->height + margin ? screen_height - osd->height - margin : 0;
    osd->plane = pindi_osd_find_plane(fd, crtc, video_plane);
    if (!osd->plane) {
        fprintf(stderr, "[osd] no separate ARGB overlay plane; source label disabled\n");
        return 0;
    }
    osd->fd = fd;
    osd->crtc = crtc;
    pindi_osd_raise_plane(osd);
    struct drm_mode_create_dumb create;
    memset(&create, 0, sizeof(create));
    create.width = osd->width;
    create.height = osd->height;
    create.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0)
        return pindi_osd_unavailable(osd);
    osd->handle = create.handle;
    osd->pitch = create.pitch;
    osd->size = create.size;
    uint32_t handles[4] = {osd->handle, 0, 0, 0};
    uint32_t pitches[4] = {osd->pitch, 0, 0, 0};
    uint32_t offsets[4] = {0, 0, 0, 0};
    if (drmModeAddFB2(fd, osd->width, osd->height, DRM_FORMAT_ARGB8888,
                      handles, pitches, offsets, &osd->fb, 0) != 0)
        return pindi_osd_unavailable(osd);
    struct drm_mode_map_dumb map;
    memset(&map, 0, sizeof(map));
    map.handle = osd->handle;
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0)
        return pindi_osd_unavailable(osd);
    osd->map = mmap(NULL, osd->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    if (osd->map == MAP_FAILED) return pindi_osd_unavailable(osd);

    uint8_t* pixels = (uint8_t*)osd->map;
    for (uint32_t row = 0; row < osd->height; ++row) {
        uint32_t* dst = (uint32_t*)(pixels + (size_t)row * osd->pitch);
        for (uint32_t column = 0; column < osd->width; ++column)
            dst[column] = 0xC0101418u;
    }
    uint32_t cursor = padding;
    for (size_t i = 0; i < length; ++i) {
        pindi_osd_draw_char(osd, cursor, padding, (unsigned char)label[i], scale);
        cursor += 6u * scale;
    }

    const char* duration = getenv("PINDI_OSD_SECONDS");
    char* end = NULL;
    long seconds = duration ? strtol(duration, &end, 10) : 5;
    if (!duration || !*duration || !end || *end || seconds < 1 || seconds > 30) seconds = 5;
    osd->duration_ns = (uint64_t)seconds * 1000000000ULL;
    fprintf(stderr, "[osd] source label ready, %ux%u at +%u+%u for %ld seconds\n",
            osd->width, osd->height, osd->x, osd->y, seconds);
    return 1;
}

static inline void pindi_osd_close(PindiOsd* osd) {
    if (osd->fd < 0) return;
    if (osd->visible && osd->plane)
        drmModeSetPlane(osd->fd, osd->plane, osd->crtc, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    pindi_osd_release(osd);
}

static inline void pindi_osd_tick(PindiOsd* osd) {
    if (osd->fd < 0 || !osd->fb || !osd->plane || !osd->map) return;
    if (osd->shown_at_ns && !osd->visible) return;
    const uint64_t now = pindi_osd_now_ns();
    if (!now) return;
    if (!osd->shown_at_ns) {
        if (drmModeSetPlane(osd->fd, osd->plane, osd->crtc, osd->fb, 0,
                            osd->x, osd->y, osd->width, osd->height,
                            0, 0, ((uint64_t)osd->width) << 16,
                            ((uint64_t)osd->height) << 16) == 0) {
            osd->shown_at_ns = now;
            osd->visible = 1;
            fprintf(stderr, "[osd] source label shown\n");
        } else {
            fprintf(stderr, "[osd] source label plane update failed; continuing without overlay\n");
            pindi_osd_release(osd);
        }
        return;
    }
    if (osd->visible && now >= osd->shown_at_ns + osd->duration_ns) {
        if (drmModeSetPlane(osd->fd, osd->plane, osd->crtc, 0, 0, 0, 0,
                            0, 0, 0, 0, 0, 0) == 0) {
            osd->visible = 0;
            fprintf(stderr, "[osd] source label hidden\n");
        } else {
            fprintf(stderr, "[osd] source label disable failed; releasing overlay\n");
        }
        pindi_osd_release(osd);
    }
}

#ifdef __cplusplus
}
#endif
