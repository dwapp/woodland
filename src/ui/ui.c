// SPDX-License-Identifier: GPL-2.0-only
#include <stdlib.h>
#include <string.h>

#include <drm_fourcc.h>
#include <wlr/interfaces/wlr_buffer.h>

#include "ui.h"

struct woodland_cairo_buffer {
    struct wlr_buffer base;
    cairo_surface_t *surface;
};

static void cairo_buffer_destroy(struct wlr_buffer *wlr_buffer)
{
    struct woodland_cairo_buffer *b = wl_container_of(wlr_buffer, b, base);
    if (b->surface) {
        cairo_surface_destroy(b->surface);
    }
    wlr_buffer_finish(&b->base);
    free(b);
}

static bool cairo_buffer_begin_data_ptr_access(struct wlr_buffer *wlr_buffer, uint32_t flags,
                                               void **data, uint32_t *format, size_t *stride)
{
    (void)flags;
    struct woodland_cairo_buffer *b = wl_container_of(wlr_buffer, b, base);
    if (!b || !b->surface || cairo_surface_status(b->surface) != CAIRO_STATUS_SUCCESS) {
        return false;
    }
    cairo_surface_flush(b->surface);
    *data = cairo_image_surface_get_data(b->surface);
    *format = DRM_FORMAT_ARGB8888;
    *stride = (size_t)cairo_image_surface_get_stride(b->surface);
    return true;
}

static void cairo_buffer_end_data_ptr_access(struct wlr_buffer *wlr_buffer)
{
    struct woodland_cairo_buffer *b = wl_container_of(wlr_buffer, b, base);
    cairo_surface_mark_dirty(b->surface);
}

static const struct wlr_buffer_impl cairo_buffer_impl = {
    .destroy = cairo_buffer_destroy,
    .begin_data_ptr_access = cairo_buffer_begin_data_ptr_access,
    .end_data_ptr_access = cairo_buffer_end_data_ptr_access,
};

struct wlr_buffer *woodland_ui_wrap_cairo_surface(cairo_surface_t *surf, int width, int height)
{
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        if (surf) {
            cairo_surface_destroy(surf);
        }
        return NULL;
    }
    struct woodland_cairo_buffer *b = calloc(1, sizeof(*b));
    if (!b) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    b->surface = surf;
    int px_w = cairo_image_surface_get_width(surf);
    int px_h = cairo_image_surface_get_height(surf);
    wlr_buffer_init(&b->base, &cairo_buffer_impl, px_w > 0 ? px_w : width,
                    px_h > 0 ? px_h : height);
    return &b->base;
}

bool woodland_ui_is_zh_locale(void)
{
    const char *lang = getenv("LC_ALL");
    if (!lang || !*lang) {
        lang = getenv("LC_MESSAGES");
    }
    if (!lang || !*lang) {
        lang = getenv("LANG");
    }
    return lang && strncmp(lang, "zh", 2) == 0;
}
