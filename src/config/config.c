// SPDX-License-Identifier: GPL-2.0-only
#include "toml.h"
#include "util/json.h"
#include "util/log.h"
#include "layout.h"
#include "woodland_config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/util/log.h>

/* [animation] 时长范围 [0,1000]；越界视为无效，返回 false 且不改 *out */
static bool anim_parse_ms(int64_t v, uint32_t *out)
{
    if (v < 0 || v > 1000) {
        wlr_log(WLR_INFO, "config: [animation] duration_ms out of range [0,1000], ignored");
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

/* 曲线串无效时保留原曲线,并记一条日志 */
static void anim_parse_curve(const char *text, struct woodland_anim_curve *curve)
{
    if (!text) {
        return;
    }
    if (!woodland_anim_curve_parse(text, curve)) {
        wlr_log(WLR_INFO, "config: [animation] unknown curve '%s', keeping default", text);
    }
}

/*
 * 子表 [animation.<event>]：只应用子表里显式写出的键。
 * 全局 duration_ms 的继承由调用方在这之前统一做（不依赖子表是否存在）。
 */
static void anim_parse_event(const struct toml_doc *doc, const char *path,
                             struct woodland_config_animation_event *ev)
{
    const struct toml_table *tbl = toml_find_table(doc, path);
    if (!tbl) {
        return;
    }
    ev->enabled = toml_get_bool(tbl, "enabled", ev->enabled);
    const struct toml_value *dur = toml_get(tbl, "duration_ms");
    if (dur && dur->type == TOML_INT) {
        anim_parse_ms(dur->i, &ev->duration_ms);
    } else if (dur) {
        wlr_log(WLR_INFO, "config: [animation] duration_ms must be an integer, ignored");
    }
}

static uint32_t parse_color(const char *hex, uint32_t def)
{
    if (!hex || *hex != '#') {
        return def;
    }
    hex++;
    size_t len = strlen(hex);
    unsigned int r = 0, g = 0, b = 0, a = 255;
    if (len == 6) {
        if (sscanf(hex, "%02x%02x%02x", &r, &g, &b) == 3) {
            return (a << 24) | (r << 16) | (g << 8) | b;
        }
    } else if (len == 8) {
        if (sscanf(hex, "%02x%02x%02x%02x", &r, &g, &b, &a) == 4) {
            return (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    return def;
}

static enum wl_output_transform parse_transform(const char *name)
{
    if (!name) {
        return WL_OUTPUT_TRANSFORM_NORMAL;
    }
    if (strcmp(name, "90") == 0)
        return WL_OUTPUT_TRANSFORM_90;
    if (strcmp(name, "180") == 0)
        return WL_OUTPUT_TRANSFORM_180;
    if (strcmp(name, "270") == 0)
        return WL_OUTPUT_TRANSFORM_270;
    if (strcmp(name, "flipped") == 0)
        return WL_OUTPUT_TRANSFORM_FLIPPED;
    if (strcmp(name, "flipped-90") == 0)
        return WL_OUTPUT_TRANSFORM_FLIPPED_90;
    if (strcmp(name, "flipped-180") == 0)
        return WL_OUTPUT_TRANSFORM_FLIPPED_180;
    if (strcmp(name, "flipped-270") == 0)
        return WL_OUTPUT_TRANSFORM_FLIPPED_270;
    return WL_OUTPUT_TRANSFORM_NORMAL;
}

static const char *touchpad_tap_map_name(enum woodland_touchpad_tap_map v)
{
    switch (v) {
    case WOODLAND_TOUCHPAD_TAP_MAP_LRM:
        return "lrm";
    case WOODLAND_TOUCHPAD_TAP_MAP_LMR:
        return "lmr";
    case WOODLAND_TOUCHPAD_TAP_MAP_UNSET:
        break;
    }
    return "unset";
}

static const char *touchpad_click_method_name(enum woodland_touchpad_click_method v)
{
    switch (v) {
    case WOODLAND_TOUCHPAD_CLICK_METHOD_NONE:
        return "none";
    case WOODLAND_TOUCHPAD_CLICK_METHOD_BUTTON_AREAS:
        return "button_areas";
    case WOODLAND_TOUCHPAD_CLICK_METHOD_CLICKFINGER:
        return "clickfinger";
    case WOODLAND_TOUCHPAD_CLICK_METHOD_UNSET:
        break;
    }
    return "unset";
}

static const char *touchpad_clickfinger_map_name(enum woodland_touchpad_clickfinger_map v)
{
    switch (v) {
    case WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LRM:
        return "lrm";
    case WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LMR:
        return "lmr";
    case WOODLAND_TOUCHPAD_CLICKFINGER_MAP_UNSET:
        break;
    }
    return "unset";
}

static const char *touchpad_scroll_method_name(enum woodland_touchpad_scroll_method v)
{
    switch (v) {
    case WOODLAND_TOUCHPAD_SCROLL_METHOD_NONE:
        return "none";
    case WOODLAND_TOUCHPAD_SCROLL_METHOD_2FG:
        return "twofinger";
    case WOODLAND_TOUCHPAD_SCROLL_METHOD_EDGE:
        return "edge";
    case WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET:
        break;
    }
    return "unset";
}

static const char *touchpad_send_events_name(enum woodland_touchpad_send_events v)
{
    switch (v) {
    case WOODLAND_TOUCHPAD_SEND_EVENTS_ENABLED:
        return "enabled";
    case WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED:
        return "disabled";
    case WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE:
        return "disabled_on_external_mouse";
    case WOODLAND_TOUCHPAD_SEND_EVENTS_UNSET:
        break;
    }
    return "unset";
}

/* 三态布尔：只有键存在且确实是 bool 才覆盖；类型写错当没写（保留 unset） */
static enum woodland_tri parse_tri(const struct toml_table *tbl, const char *key,
                                   enum woodland_tri def)
{
    const struct toml_value *v = toml_get(tbl, key);
    if (!v || v->type != TOML_BOOL) {
        return def;
    }
    return v->b ? WOODLAND_TRI_TRUE : WOODLAND_TRI_FALSE;
}

/*
 * [input.touchpad] 扩展项：枚举字符串/三态布尔/按钮号。
 * 认不出的值一律忽略（保留 unset），不把设备改成奇怪状态；写错类型同理。
 * 对应 labwc src/config/rcxml.c fill_libinput_category() 的语义。
 */
static void parse_touchpad_extended(const struct toml_table *tp,
                                    struct woodland_config_touchpad *out)
{
    const char *s = toml_get_string(tp, "tap_button_map", NULL);
    if (s) {
        if (strcmp(s, "lrm") == 0) {
            out->tap_button_map = WOODLAND_TOUCHPAD_TAP_MAP_LRM;
        } else if (strcmp(s, "lmr") == 0) {
            out->tap_button_map = WOODLAND_TOUCHPAD_TAP_MAP_LMR;
        } else {
            wlr_log(WLR_ERROR, "config: invalid touchpad tap_button_map '%s'", s);
        }
    }

    out->tap_and_drag = parse_tri(tp, "tap_and_drag", out->tap_and_drag);
    out->drag_lock = parse_tri(tp, "drag_lock", out->drag_lock);
    out->dwt = parse_tri(tp, "dwt", out->dwt);
    out->middle_emulation = parse_tri(tp, "middle_emulation", out->middle_emulation);
    out->left_handed = parse_tri(tp, "left_handed", out->left_handed);

    s = toml_get_string(tp, "click_method", NULL);
    if (s) {
        if (strcmp(s, "none") == 0) {
            out->click_method = WOODLAND_TOUCHPAD_CLICK_METHOD_NONE;
        } else if (strcmp(s, "button_areas") == 0) {
            out->click_method = WOODLAND_TOUCHPAD_CLICK_METHOD_BUTTON_AREAS;
        } else if (strcmp(s, "clickfinger") == 0) {
            out->click_method = WOODLAND_TOUCHPAD_CLICK_METHOD_CLICKFINGER;
        } else {
            wlr_log(WLR_ERROR, "config: invalid touchpad click_method '%s'", s);
        }
    }

    s = toml_get_string(tp, "clickfinger_button_map", NULL);
    if (s) {
        if (strcmp(s, "lrm") == 0) {
            out->clickfinger_button_map = WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LRM;
        } else if (strcmp(s, "lmr") == 0) {
            out->clickfinger_button_map = WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LMR;
        } else {
            wlr_log(WLR_ERROR, "config: invalid touchpad clickfinger_button_map '%s'", s);
        }
    }

    s = toml_get_string(tp, "scroll_method", NULL);
    if (s) {
        if (strcmp(s, "none") == 0) {
            out->scroll_method = WOODLAND_TOUCHPAD_SCROLL_METHOD_NONE;
        } else if (strcmp(s, "twofinger") == 0) {
            out->scroll_method = WOODLAND_TOUCHPAD_SCROLL_METHOD_2FG;
        } else if (strcmp(s, "edge") == 0) {
            out->scroll_method = WOODLAND_TOUCHPAD_SCROLL_METHOD_EDGE;
        } else if (strcmp(s, "onbutton") == 0) {
            /*
             * libinput 的触摸板只报 2FG / EDGE（实测 ELAN06FA:
             * scroll_get_methods() == 0x3），上游触摸板实现从不提供
             * ON_BUTTON_DOWN。接受这个值只会让用户以为按住某键能滚动，
             * 实际永远被能力检查跳过。
             */
            wlr_log(WLR_ERROR,
                    "config: touchpad scroll_method 'onbutton' is not supported by "
                    "touchpad devices (only none/twofinger/edge), ignored");
        } else {
            wlr_log(WLR_ERROR, "config: invalid touchpad scroll_method '%s'", s);
        }
    }

    s = toml_get_string(tp, "send_events_mode", NULL);
    if (s) {
        if (strcmp(s, "enabled") == 0) {
            out->send_events_mode = WOODLAND_TOUCHPAD_SEND_EVENTS_ENABLED;
        } else if (strcmp(s, "disabled") == 0) {
            out->send_events_mode = WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED;
        } else if (strcmp(s, "disabled_on_external_mouse") == 0) {
            out->send_events_mode = WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE;
        } else {
            wlr_log(WLR_ERROR, "config: invalid touchpad send_events_mode '%s'", s);
        }
    }
}

void woodland_config_default_init(struct woodland_config *config)
{
    if (!config) {
        return;
    }
    memset(config, 0, sizeof(*config));

    /* [general] */
    config->general.placement_policy = WOODLAND_PLACE_CASCADE;
    config->general.placement_specified = false;
    config->general.workspace_count = WOODLAND_WORKSPACE_COUNT_DEFAULT;
    /* 默认 stacking：不排几何，窗口几何仍由 placement / 贴边 / 拖动决定。 */
    config->general.default_layout = WOODLAND_LAYOUT_STACKING;
    config->general.focus_follows_mouse = false;
    config->general.snap_distance = WOODLAND_SNAP_DISTANCE;
    config->general.snap_preview = true;
    /* 天蓝 #0080ff，边框 75% 不透明；填充 25%，边框 2px */
    config->general.snap_preview_color = 0xBF0080FF;
    config->general.snap_preview_color_specified = false;
    config->general.snap_preview_opacity = 0.25;
    config->general.snap_preview_border_width = 2;
    config->general.allow_tearing = false;

    /* [decorations] */
    config->ssd.enabled = true;
    config->ssd.titlebar_height = WOODLAND_SSD_TITLEBAR_H;
    config->ssd.border_width = WOODLAND_SSD_BORDER_W;
    config->ssd.button_width = WOODLAND_SSD_BUTTON_W;
    config->ssd.resize_grab_width = WOODLAND_SSD_RESIZE_GRAB_W;
    /* 圆角半径只从 [effects] corner_radius 或协议覆盖来（见下方 effects 段） */
    config->ssd.font = strdup("sans 10");
    /* 中性灰阶，与右键窗口菜单（window_menu.c）统一，避免"米黄标题栏 + 白菜单" */
    config->ssd.active_title_color = 0xFFF4F4F4;    /* #f4f4f4 */
    config->ssd.inactive_title_color = 0xFFF9F9F9;  /* #f9f9f9 */
    config->ssd.active_border_color = 0xFFCCCCCC;   /* #cccccc */
    config->ssd.inactive_border_color = 0xFFCCCCCC; /* #cccccc */

    /* [input.keyboard] */
    config->keyboard.layout = NULL;
    config->keyboard.variant = NULL;
    config->keyboard.options = NULL;
    config->keyboard.model = NULL;
    config->keyboard.repeat_rate = 25;
    config->keyboard.repeat_delay = 600;

    /* [input.touchpad] */
    config->touchpad.tap_to_click = false;
    config->touchpad.natural_scroll = false;
    config->touchpad.accel_speed = 0.0;
    config->touchpad.accel_profile = strdup("adaptive");
    /* 扩展项：零值 = UNSET，不覆盖 libinput 设备默认 */
    config->touchpad.tap_button_map = WOODLAND_TOUCHPAD_TAP_MAP_UNSET;
    config->touchpad.tap_and_drag = WOODLAND_TRI_UNSET;
    config->touchpad.drag_lock = WOODLAND_TRI_UNSET;
    config->touchpad.dwt = WOODLAND_TRI_UNSET;
    config->touchpad.click_method = WOODLAND_TOUCHPAD_CLICK_METHOD_UNSET;
    config->touchpad.clickfinger_button_map = WOODLAND_TOUCHPAD_CLICKFINGER_MAP_UNSET;
    config->touchpad.middle_emulation = WOODLAND_TRI_UNSET;
    config->touchpad.left_handed = WOODLAND_TRI_UNSET;
    config->touchpad.scroll_method = WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET;
    config->touchpad.send_events_mode = WOODLAND_TOUCHPAD_SEND_EVENTS_UNSET;

    /* [cursor] */
    config->cursor.theme = strdup("default");
    config->cursor.size = 24;
    config->cursor.theme_core = true;

    /* [appearance] 字体渲染（xresources Xft.* 桥接，只读：无协议 setter，
     * 仅由 appearance.json 持久化、xsettings 发布 RESOURCE_MANAGER 时读出） */
    config->appearance.antialias = true;
    config->appearance.hinting = 1;
    config->appearance.hintstyle = strdup("hintslight");
    config->appearance.rgba = strdup("rgb");
    config->appearance.lcdfilter = strdup("lcddefault");

    /* [effects]：编译期由 -Deffects 决定 scenefx 是否参与链接，运行期可关。
     * 默认按"特效开"给，想回到朴素外观就用 enabled=false（模糊与圆角一起停）。 */
    config->effects.enabled = true;
    config->effects.blur = true;
    config->effects.blur_optimized = false;
    config->effects.blur_passes = 3;
    config->effects.blur_radius = 5;
    config->effects.blur_noise = 0.0;
    config->effects.blur_brightness = 1.0;
    config->effects.blur_contrast = 1.0;
    config->effects.blur_saturation = 1.0;
    /* 默认 4：与右键窗口菜单同为圆角，窗口与菜单观感一致；4px 足够交代
     * "圆角窗口"，再大就开始吃掉内容区了。想要直角窗口就在 [effects] 里
     * 显式写 corner_radius = 0。 */
    config->effects.corner_radius = 4;
    config->effects.shadow = false;
    config->effects.shadow_radius = 20;
    config->effects.shadow_offset_x = 0;
    config->effects.shadow_offset_y = 4;
    config->effects.shadow_color = 0x4D000000; /* #0000004d */

    /* [animation]:默认开,时长克制;workspace 过渡(P3)默认关 */
    config->animation.enabled = true;
    config->animation.duration_ms = 160;
    config->animation.curve = (struct woodland_anim_curve){.kind = WOODLAND_ANIM_EASE_OUT_CUBIC};
    config->animation.open = (struct woodland_config_animation_event){true, 120};
    config->animation.close = (struct woodland_config_animation_event){true, 140};
    config->animation.minimize = (struct woodland_config_animation_event){true, 140};
    config->animation.geometry = (struct woodland_config_animation_event){true, 180};
    config->animation.geometry_resize = config->animation.geometry;
    config->animation.workspace = (struct woodland_config_animation_event){false, 200};
    config->animation.geometry_curve = config->animation.curve;
    config->animation.geometry_resize_curve = config->animation.geometry_curve;

    /* [xwayland] */
    config->xwayland.scale_filter = WOODLAND_SCALE_FILTER_SMART;
    config->xwayland.native_resolution = true;
    config->xwayland.xsettings = true;

    /* [a11y] */
    config->a11y.magnifier_step = WOODLAND_MAGNIFIER_STEP_DEFAULT;
    config->a11y.magnifier_animate = true;

    /* [[output]] */
    wl_list_init(&config->output_rules);
    wl_list_init(&config->window_rules);
}

struct woodland_config *woodland_config_create_default(void)
{
    struct woodland_config *config = calloc(1, sizeof(*config));
    if (!config) {
        return NULL;
    }
    woodland_config_default_init(config);
    return config;
}

static void free_output_rules(struct wl_list *list)
{
    struct woodland_config_output_rule *rule, *tmp;
    wl_list_for_each_safe(rule, tmp, list, link)
    {
        wl_list_remove(&rule->link);
        free(rule->name);
        free(rule->mode);
        free(rule);
    }
}

void woodland_config_destroy(struct woodland_config *config)
{
    if (!config) {
        return;
    }
    free(config->loaded_path);
    free(config->ssd.font);
    free(config->keyboard.layout);
    free(config->keyboard.variant);
    free(config->keyboard.options);
    free(config->keyboard.model);
    free(config->touchpad.accel_profile);
    free(config->cursor.theme);
    free(config->appearance.icon_theme);
    free(config->appearance.monospace_font);
    free(config->appearance.hintstyle);
    free(config->appearance.rgba);
    free(config->appearance.lcdfilter);
    free_output_rules(&config->output_rules);
    woodland_config_free_window_rules(config);
    free(config);
}

static void parse_output_table(const struct toml_table *tbl, struct woodland_config *cfg)
{
    const char *name = toml_get_string(tbl, "name", NULL);
    if (!name) {
        return;
    }

    struct woodland_config_output_rule *rule = calloc(1, sizeof(*rule));
    if (!rule) {
        return;
    }
    rule->name = strdup(name);
    const char *mode_str = toml_get_string(tbl, "mode", "preferred");
    rule->mode = strdup(mode_str);
    rule->scale = toml_get_float(tbl, "scale", 1.0);
    if (rule->scale <= 0.0) {
        rule->scale = 1.0;
    }
    rule->enabled = toml_get_bool(tbl, "enabled", true);
    rule->adaptive_sync = toml_get_bool(tbl, "adaptive_sync", false);
    rule->transform = parse_transform(toml_get_string(tbl, "transform", "normal"));

    /* position: [x, y] 或 "auto" */
    const struct toml_value *pos_val = toml_get(tbl, "position");
    if (pos_val && pos_val->type == TOML_ARRAY && pos_val->arr.count >= 2) {
        if (pos_val->arr.items[0].type == TOML_INT && pos_val->arr.items[1].type == TOML_INT) {
            rule->x = (int32_t)pos_val->arr.items[0].i;
            rule->y = (int32_t)pos_val->arr.items[1].i;
            rule->auto_position = false;
        } else {
            rule->auto_position = true;
        }
    } else {
        rule->auto_position = true;
    }

    wl_list_insert(cfg->output_rules.prev, &rule->link);
}

struct woodland_config *woodland_config_parse_string(const char *content, size_t len,
                                                     const char *source_name)
{
    struct woodland_config *cfg = woodland_config_create_default();
    if (!cfg) {
        return NULL;
    }

    if (!content || len == 0 || !*content) {
        return cfg;
    }
    if (len > TOML_MAX_INPUT_BYTES) {
        wlr_log(WLR_ERROR, "config: %s exceeds maximum size (%d bytes) (using defaults)",
                source_name ? source_name : "<memory>", TOML_MAX_INPUT_BYTES);
        return cfg;
    }

    char *bounded = strndup(content, len);
    if (!bounded) {
        return cfg;
    }

    char errbuf[256] = {0};
    struct toml_doc *doc = toml_parse(bounded, errbuf, sizeof(errbuf));
    free(bounded);
    if (!doc) {
        wlr_log(WLR_ERROR, "config: syntax error in %s: %s (using defaults)",
                source_name ? source_name : "<memory>", errbuf);
        return cfg;
    }

    /* 1. [general] */
    const struct toml_table *gen = toml_find_table(doc, "general");
    if (!gen) {
        gen = doc->root;
    }
    if (gen) {
        const char *policy_str = toml_get_string(gen, "placement_policy", NULL);
        if (policy_str) {
            enum woodland_placement_policy p;
            if (woodland_placement_policy_parse(policy_str, &p)) {
                cfg->general.placement_policy = p;
                cfg->general.placement_specified = true;
            }
        }
        int64_t ws = toml_get_int(gen, "workspace_count", cfg->general.workspace_count);
        if (ws >= 1 && ws <= WOODLAND_WORKSPACE_COUNT_MAX) {
            cfg->general.workspace_count = (uint32_t)ws;
        }
        /* 认不出的布局名当没写：继续用 stacking，而不是把会话搞成不排也不浮。 */
        const char *layout_str = toml_get_string(gen, "default_layout", NULL);
        if (layout_str) {
            enum woodland_layout_mode mode;
            if (woodland_layout_mode_parse(layout_str, &mode)) {
                cfg->general.default_layout = (uint32_t)mode;
            }
        }
        const char *focus_str = toml_get_string(gen, "focus_policy", NULL);
        if (focus_str) {
            cfg->general.focus_follows_mouse = (strcmp(focus_str, "sloppy") == 0);
        }
        int64_t snap = toml_get_int(gen, "snap_distance", cfg->general.snap_distance);
        if (snap >= 0) {
            cfg->general.snap_distance = (int32_t)snap;
        }
        cfg->general.snap_preview =
            toml_get_bool(gen, "snap_preview", cfg->general.snap_preview);
        /* 颜色写错（不是 #RRGGBB/#RRGGBBAA）就当没写：继续保持"跟随强调色"，
         * 而不是把一个能解析出 0 的半截值当成用户的意愿 */
        uint32_t preview_color =
            parse_color(toml_get_string(gen, "snap_preview_color", NULL), 0);
        if (preview_color) {
            cfg->general.snap_preview_color = preview_color;
            cfg->general.snap_preview_color_specified = true;
        }
        double preview_opacity = toml_get_float(gen, "snap_preview_opacity",
                                                cfg->general.snap_preview_opacity);
        if (preview_opacity >= 0.0 && preview_opacity <= 1.0) {
            cfg->general.snap_preview_opacity = preview_opacity;
        }
        int64_t preview_border = toml_get_int(gen, "snap_preview_border_width",
                                              cfg->general.snap_preview_border_width);
        if (preview_border >= 0 && preview_border <= 32) {
            cfg->general.snap_preview_border_width = (int32_t)preview_border;
        }
        cfg->general.allow_tearing =
            toml_get_bool(gen, "allow_tearing", cfg->general.allow_tearing);
    }

    /* 2. [decorations]：font 与 titlebar_height 已交给 treeland-appearance
     * 持久化（appearance.json）作为唯一权威，这里不再解析，避免同一字段
     * 两个来源互相覆盖。其余键照旧。 */
    const struct toml_table *ssd = toml_find_table(doc, "decorations");
    if (ssd) {
        cfg->ssd.enabled = toml_get_bool(ssd, "enabled", cfg->ssd.enabled);
        int64_t bw = toml_get_int(ssd, "border_width", cfg->ssd.border_width);
        if (bw >= 0 && bw < 50) {
            cfg->ssd.border_width = (int32_t)bw;
        }
        int64_t btn_w = toml_get_int(ssd, "button_width", cfg->ssd.button_width);
        if (btn_w > 0 && btn_w < 200) {
            cfg->ssd.button_width = (int32_t)btn_w;
        }
        int64_t rgw = toml_get_int(ssd, "resize_grab_width", cfg->ssd.resize_grab_width);
        if (rgw >= 0 && rgw < 50) {
            cfg->ssd.resize_grab_width = (int32_t)rgw;
        }
        if (toml_get(ssd, "font") || toml_get(ssd, "titlebar_height")) {
            wlr_log(WLR_INFO,
                    "config: [decorations] font/titlebar_height moved to appearance.json "
                    "(treeland-appearance), ignoring legacy keys");
        }
        cfg->ssd.active_title_color = parse_color(toml_get_string(ssd, "active_title_color", NULL),
                                                  cfg->ssd.active_title_color);
        cfg->ssd.inactive_title_color = parse_color(
            toml_get_string(ssd, "inactive_title_color", NULL), cfg->ssd.inactive_title_color);
        cfg->ssd.active_border_color = parse_color(
            toml_get_string(ssd, "active_border_color", NULL), cfg->ssd.active_border_color);
        cfg->ssd.inactive_border_color = parse_color(
            toml_get_string(ssd, "inactive_border_color", NULL), cfg->ssd.inactive_border_color);
        /* "用户显式指定过颜色"：任意一个键出现就算。这决定深色方案能不能
         * 盖掉颜色——没写过才是"默认"，写过就是"我要这个"。 */
        cfg->ssd.colors_specified =
            toml_get(ssd, "active_title_color") || toml_get(ssd, "inactive_title_color") ||
            toml_get(ssd, "active_border_color") || toml_get(ssd, "inactive_border_color");
    }

    /* 3. [input.keyboard] 或 [keyboard] */
    const struct toml_table *kb = toml_find_table(doc, "input.keyboard");
    if (!kb) {
        kb = toml_find_table(doc, "keyboard");
    }
    if (kb) {
        const char *layout = toml_get_string(kb, "layout", NULL);
        if (layout) {
            free(cfg->keyboard.layout);
            cfg->keyboard.layout = strdup(layout);
        }
        const char *variant = toml_get_string(kb, "variant", NULL);
        if (variant) {
            free(cfg->keyboard.variant);
            cfg->keyboard.variant = strdup(variant);
        }
        const char *options = toml_get_string(kb, "options", NULL);
        if (options) {
            free(cfg->keyboard.options);
            cfg->keyboard.options = strdup(options);
        }
        const char *model = toml_get_string(kb, "model", NULL);
        if (model) {
            free(cfg->keyboard.model);
            cfg->keyboard.model = strdup(model);
        }
        int64_t rate = toml_get_int(kb, "repeat_rate", cfg->keyboard.repeat_rate);
        if (rate > 0) {
            cfg->keyboard.repeat_rate = (int32_t)rate;
        }
        int64_t delay = toml_get_int(kb, "repeat_delay", cfg->keyboard.repeat_delay);
        if (delay > 0) {
            cfg->keyboard.repeat_delay = (int32_t)delay;
        }
    }

    /* 4. [input.touchpad] 或 [touchpad] */
    const struct toml_table *tp = toml_find_table(doc, "input.touchpad");
    if (!tp) {
        tp = toml_find_table(doc, "touchpad");
    }
    if (tp) {
        cfg->touchpad.tap_to_click = toml_get_bool(tp, "tap_to_click", cfg->touchpad.tap_to_click);
        cfg->touchpad.natural_scroll =
            toml_get_bool(tp, "natural_scroll", cfg->touchpad.natural_scroll);
        cfg->touchpad.accel_speed = toml_get_float(tp, "accel_speed", cfg->touchpad.accel_speed);
        if (cfg->touchpad.accel_speed < -1.0)
            cfg->touchpad.accel_speed = -1.0;
        if (cfg->touchpad.accel_speed > 1.0)
            cfg->touchpad.accel_speed = 1.0;
        const char *prof = toml_get_string(tp, "accel_profile", NULL);
        if (prof) {
            free(cfg->touchpad.accel_profile);
            cfg->touchpad.accel_profile = strdup(prof);
        }
        parse_touchpad_extended(tp, &cfg->touchpad);
    }

    /* 5. [cursor] 的 theme/size 已交给 treeland-appearance 持久化
     * （appearance.json）作为唯一权威，config.toml 不再解析这两个键。 */
    const struct toml_table *cur = toml_find_table(doc, "cursor");
    if (cur && (toml_get(cur, "theme") || toml_get(cur, "size"))) {
        wlr_log(WLR_INFO,
                "config: [cursor] theme/size moved to appearance.json "
                "(treeland-appearance), ignoring legacy keys");
    }

    /* 6. [effects]：corner_radius 同样交给 appearance.json，其余键照旧。 */
    const struct toml_table *fx = toml_find_table(doc, "effects");
    if (fx) {
        if (toml_get(fx, "corner_radius")) {
            wlr_log(WLR_INFO,
                    "config: [effects] corner_radius moved to appearance.json "
                    "(treeland-appearance), ignoring legacy key");
        }
        cfg->effects.enabled = toml_get_bool(fx, "enabled", cfg->effects.enabled);
        cfg->effects.blur = toml_get_bool(fx, "blur", cfg->effects.blur);
        cfg->effects.blur_optimized =
            toml_get_bool(fx, "blur_optimized", cfg->effects.blur_optimized);
        int64_t bp = toml_get_int(fx, "blur_passes", cfg->effects.blur_passes);
        if (bp >= 1 && bp <= 8) {
            cfg->effects.blur_passes = (int32_t)bp;
        }
        int64_t br = toml_get_int(fx, "blur_radius", cfg->effects.blur_radius);
        if (br >= 1 && br <= 32) {
            cfg->effects.blur_radius = (int32_t)br;
        }
        double bnoise = toml_get_float(fx, "blur_noise", cfg->effects.blur_noise);
        if (bnoise >= 0.0 && bnoise <= 1.0) {
            cfg->effects.blur_noise = bnoise;
        }
        double bbright = toml_get_float(fx, "blur_brightness", cfg->effects.blur_brightness);
        if (bbright >= 0.0 && bbright <= 2.0) {
            cfg->effects.blur_brightness = bbright;
        }
        double bcont = toml_get_float(fx, "blur_contrast", cfg->effects.blur_contrast);
        if (bcont >= 0.0 && bcont <= 2.0) {
            cfg->effects.blur_contrast = bcont;
        }
        double bsat = toml_get_float(fx, "blur_saturation", cfg->effects.blur_saturation);
        if (bsat >= 0.0 && bsat <= 2.0) {
            cfg->effects.blur_saturation = bsat;
        }
        cfg->effects.shadow = toml_get_bool(fx, "shadow", cfg->effects.shadow);
        int64_t sr = toml_get_int(fx, "shadow_radius", cfg->effects.shadow_radius);
        if (sr >= 0 && sr <= WOODLAND_SSD_MAX_SIZE) {
            cfg->effects.shadow_radius = (int32_t)sr;
        }
        int64_t sdx = toml_get_int(fx, "shadow_offset_x", cfg->effects.shadow_offset_x);
        if (sdx >= -WOODLAND_SSD_MAX_SIZE && sdx <= WOODLAND_SSD_MAX_SIZE) {
            cfg->effects.shadow_offset_x = (int32_t)sdx;
        }
        int64_t sdy = toml_get_int(fx, "shadow_offset_y", cfg->effects.shadow_offset_y);
        if (sdy >= -WOODLAND_SSD_MAX_SIZE && sdy <= WOODLAND_SSD_MAX_SIZE) {
            cfg->effects.shadow_offset_y = (int32_t)sdy;
        }
        cfg->effects.shadow_color =
            parse_color(toml_get_string(fx, "shadow_color", NULL), cfg->effects.shadow_color);
    }
    /* 6b. [animation]:总开关 + 每事件子表,时长统一 clamp [0,1000] */
    const struct toml_table *anim = toml_find_table(doc, "animation");
    if (anim) {
        cfg->animation.enabled = toml_get_bool(anim, "enabled", cfg->animation.enabled);
        uint32_t g;
        const struct toml_value *gdur = toml_get(anim, "duration_ms");
        if (gdur && gdur->type != TOML_INT) {
            wlr_log(WLR_INFO, "config: [animation] duration_ms must be an integer, ignored");
        }
        if (gdur && gdur->type == TOML_INT && anim_parse_ms(gdur->i, &g)) {
            /* 有效的显式全局时长是各事件的默认值，无论对应子表是否存在；
             * 越界则整段跳过，各事件保持各自内置默认 */
            cfg->animation.duration_ms = g;
            cfg->animation.open.duration_ms = g;
            cfg->animation.close.duration_ms = g;
            cfg->animation.minimize.duration_ms = g;
            cfg->animation.geometry.duration_ms = g;
            cfg->animation.geometry_resize.duration_ms = g;
            cfg->animation.workspace.duration_ms = g;
        }
        anim_parse_curve(toml_get_string(anim, "curve", NULL), &cfg->animation.curve);
        cfg->animation.geometry_curve = cfg->animation.curve;
        cfg->animation.geometry_resize_curve = cfg->animation.curve;
    }
    anim_parse_event(doc, "animation.open", &cfg->animation.open);
    anim_parse_event(doc, "animation.close", &cfg->animation.close);
    anim_parse_event(doc, "animation.minimize", &cfg->animation.minimize);
    anim_parse_event(doc, "animation.geometry", &cfg->animation.geometry);
    /*
     * resize 默认继承 move 的 enabled/duration（同一个 [animation.geometry] 表
     * 省略 resize 子表时，位置与尺寸时长一致，行为贴近一期）；显式的
     * [animation.geometry_resize] 表可以单独覆盖，形成独立时间线。
     */
    cfg->animation.geometry_resize = cfg->animation.geometry;
    anim_parse_event(doc, "animation.geometry_resize", &cfg->animation.geometry_resize);
    anim_parse_event(doc, "animation.workspace", &cfg->animation.workspace);
    {
        const struct toml_table *geo = toml_find_table(doc, "animation.geometry");
        if (geo) {
            anim_parse_curve(toml_get_string(geo, "curve", NULL), &cfg->animation.geometry_curve);
        }
        cfg->animation.geometry_resize_curve = cfg->animation.geometry_curve;
        const struct toml_table *geo_resize = toml_find_table(doc, "animation.geometry_resize");
        if (geo_resize) {
            anim_parse_curve(toml_get_string(geo_resize, "curve", NULL),
                             &cfg->animation.geometry_resize_curve);
        }
    }
    /* 7. [xwayland] */
    const struct toml_table *xwl = toml_find_table(doc, "xwayland");
    if (xwl) {
        cfg->xwayland.native_resolution =
            toml_get_bool(xwl, "native_resolution", cfg->xwayland.native_resolution);
        cfg->xwayland.xsettings =
            toml_get_bool(xwl, "xsettings", cfg->xwayland.xsettings);
        const char *filter = toml_get_string(xwl, "scale_filter", NULL);
        if (filter) {
            if (strcmp(filter, "nearest") == 0) {
                cfg->xwayland.scale_filter = WOODLAND_SCALE_FILTER_NEAREST;
            } else if (strcmp(filter, "linear") == 0 || strcmp(filter, "bilinear") == 0) {
                cfg->xwayland.scale_filter = WOODLAND_SCALE_FILTER_BILINEAR;
            } else if (strcmp(filter, "smart") == 0) {
                cfg->xwayland.scale_filter = WOODLAND_SCALE_FILTER_SMART;
            } else {
                wlr_log(WLR_ERROR, "config: invalid xwayland scale_filter '%s'", filter);
            }
        }
    }

    /* 8. [a11y] */
    const struct toml_table *a11y = toml_find_table(doc, "a11y");
    if (a11y) {
        int64_t step = toml_get_int(a11y, "magnifier_step", cfg->a11y.magnifier_step);
        if (step >= WOODLAND_MAGNIFIER_STEP_MIN && step <= WOODLAND_MAGNIFIER_STEP_MAX) {
            cfg->a11y.magnifier_step = (int32_t)step;
        }
        cfg->a11y.magnifier_animate =
            toml_get_bool(a11y, "magnifier_animate", cfg->a11y.magnifier_animate);
    }


    /* 9. [[output]] 数组表 */
    for (const struct toml_table *t = toml_find_table(doc, "output"); t;
         t = toml_next_table(t, "output")) {
        parse_output_table(t, cfg);
    }

    /* 10. [[window_rule]] 数组表（必须在 toml_free 之前：解析器要读行号） */
    woodland_config_parse_window_rules(doc, cfg);

    toml_free(doc);
    return cfg;
}

char *woodland_config_resolve_path(const char *path_override)
{
    if (path_override) {
        if (access(path_override, R_OK) == 0) {
            return strdup(path_override);
        }
        return NULL;
    }

    char candidate[1024];

    /* 1. $XDG_CONFIG_HOME/woodland/config.toml */
    const char *xdg_config = getenv("XDG_CONFIG_HOME");
    if (xdg_config && *xdg_config) {
        snprintf(candidate, sizeof(candidate), "%s/woodland/config.toml", xdg_config);
        if (access(candidate, R_OK) == 0) {
            return strdup(candidate);
        }
    }

    /* 2. ~/.config/woodland/config.toml */
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(candidate, sizeof(candidate), "%s/.config/woodland/config.toml", home);
        if (access(candidate, R_OK) == 0) {
            return strdup(candidate);
        }
    }

    /* 3. $XDG_CONFIG_DIRS/woodland/config.toml */
    const char *xdg_dirs = getenv("XDG_CONFIG_DIRS");
    if (xdg_dirs && *xdg_dirs) {
        char *dirs = strdup(xdg_dirs);
        if (dirs) {
            char *saveptr = NULL;
            char *dir = strtok_r(dirs, ":", &saveptr);
            while (dir) {
                snprintf(candidate, sizeof(candidate), "%s/woodland/config.toml", dir);
                if (access(candidate, R_OK) == 0) {
                    free(dirs);
                    return strdup(candidate);
                }
                dir = strtok_r(NULL, ":", &saveptr);
            }
            free(dirs);
        }
    }

    /* 4. /etc/xdg/woodland/config.toml */
    if (access("/etc/xdg/woodland/config.toml", R_OK) == 0) {
        return strdup("/etc/xdg/woodland/config.toml");
    }

    return NULL;
}

struct woodland_config *woodland_config_load(const char *path_override)
{
    struct woodland_config *cfg = NULL;
    char *path = woodland_config_resolve_path(path_override);
    if (!path) {
        wlr_log(WLR_INFO, "config: no config file found, using defaults");
        cfg = woodland_config_create_default();
        woodland_config_appearance_overlay(cfg);
        return cfg;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        wlr_log(WLR_ERROR, "config: failed to open %s: %s (using defaults)", path, strerror(errno));
        free(path);
        cfg = woodland_config_create_default();
        woodland_config_appearance_overlay(cfg);
        return cfg;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        free(path);
        cfg = woodland_config_create_default();
        woodland_config_appearance_overlay(cfg);
        return cfg;
    }
    long size = ftell(f);
    if (size < 0 || (unsigned long)size > TOML_MAX_INPUT_BYTES) {
        if (size >= 0) {
            wlr_log(WLR_ERROR, "config: %s exceeds maximum size (%d bytes) (using defaults)",
                    path, TOML_MAX_INPUT_BYTES);
        }
        fclose(f);
        free(path);
        cfg = woodland_config_create_default();
        woodland_config_appearance_overlay(cfg);
        return cfg;
    }
    rewind(f);

    char *buf = malloc(size + 1);
    if (!buf) {
        fclose(f);
        free(path);
        cfg = woodland_config_create_default();
        woodland_config_appearance_overlay(cfg);
        return cfg;
    }

    size_t read_bytes = fread(buf, 1, size, f);
    fclose(f);
    buf[read_bytes] = '\0';

    cfg = woodland_config_parse_string(buf, read_bytes, path);
    free(buf);
    if (cfg) {
        cfg->loaded_path = path;
        /* treeland-appearance 的设置独立持久化，config.toml 不再含同名字段 */
        woodland_config_appearance_overlay(cfg);
    } else {
        free(path);
    }
    return cfg;
}

void woodland_config_dump_json(const struct woodland_config *config, struct woodland_json *out)
{
    if (!config || !out) {
        return;
    }

    struct woodland_json_obj root;
    woodland_json_obj_open(&root, out);

    woodland_json_obj_str(&root, "loaded_path", config->loaded_path);

    /* general */
    woodland_json_obj_key(&root, "general");
    struct woodland_json_obj gen;
    woodland_json_obj_open(&gen, out);
    woodland_json_obj_str(&gen, "placement_policy",
                          woodland_placement_policy_name(config->general.placement_policy));
    woodland_json_obj_int(&gen, "workspace_count", config->general.workspace_count);
    woodland_json_obj_bool(&gen, "focus_follows_mouse", config->general.focus_follows_mouse);
    woodland_json_obj_int(&gen, "snap_distance", config->general.snap_distance);
    woodland_json_obj_bool(&gen, "snap_preview", config->general.snap_preview);
    /* 颜色按 0xAARRGGBB 报，和 decorations 的 *_color 同一口径 */
    woodland_json_obj_int(&gen, "snap_preview_color",
                          (long long)config->general.snap_preview_color);
    woodland_json_obj_bool(&gen, "snap_preview_color_specified",
                           config->general.snap_preview_color_specified);
    woodland_json_obj_int(&gen, "snap_preview_opacity_milli",
                          (long long)(config->general.snap_preview_opacity * 1000.0 + 0.5));
    woodland_json_obj_int(&gen, "snap_preview_border_width",
                          config->general.snap_preview_border_width);
    woodland_json_obj_bool(&gen, "allow_tearing", config->general.allow_tearing);
    woodland_json_obj_close(&gen);

    /* decorations */
    woodland_json_obj_key(&root, "decorations");
    struct woodland_json_obj ssd;
    woodland_json_obj_open(&ssd, out);
    woodland_json_obj_bool(&ssd, "enabled", config->ssd.enabled);
    woodland_json_obj_int(&ssd, "titlebar_height", config->ssd.titlebar_height);
    woodland_json_obj_int(&ssd, "border_width", config->ssd.border_width);
    woodland_json_obj_int(&ssd, "button_width", config->ssd.button_width);
    woodland_json_obj_int(&ssd, "resize_grab_width", config->ssd.resize_grab_width);
    woodland_json_obj_str(&ssd, "font", config->ssd.font);
    woodland_json_obj_int(&ssd, "active_title_color", config->ssd.active_title_color);
    woodland_json_obj_int(&ssd, "inactive_title_color", config->ssd.inactive_title_color);
    woodland_json_obj_int(&ssd, "active_border_color", config->ssd.active_border_color);
    woodland_json_obj_int(&ssd, "inactive_border_color", config->ssd.inactive_border_color);
    woodland_json_obj_close(&ssd);

    /* keyboard */
    woodland_json_obj_key(&root, "keyboard");
    struct woodland_json_obj kb;
    woodland_json_obj_open(&kb, out);
    woodland_json_obj_str(&kb, "layout", config->keyboard.layout);
    woodland_json_obj_str(&kb, "variant", config->keyboard.variant);
    woodland_json_obj_str(&kb, "options", config->keyboard.options);
    woodland_json_obj_str(&kb, "model", config->keyboard.model);
    woodland_json_obj_int(&kb, "repeat_rate", config->keyboard.repeat_rate);
    woodland_json_obj_int(&kb, "repeat_delay", config->keyboard.repeat_delay);
    woodland_json_obj_close(&kb);

    /* touchpad */
    woodland_json_obj_key(&root, "touchpad");
    struct woodland_json_obj tp;
    woodland_json_obj_open(&tp, out);
    woodland_json_obj_bool(&tp, "tap_to_click", config->touchpad.tap_to_click);
    woodland_json_obj_bool(&tp, "natural_scroll", config->touchpad.natural_scroll);
    woodland_json_obj_int(&tp, "accel_speed_milli",
                          (long long)(config->touchpad.accel_speed * 1000.0));
    woodland_json_obj_str(&tp, "accel_profile", config->touchpad.accel_profile);
    woodland_json_obj_str(&tp, "tap_button_map",
                          touchpad_tap_map_name(config->touchpad.tap_button_map));
    woodland_json_obj_str(&tp, "tap_and_drag",
                          woodland_tri_name(config->touchpad.tap_and_drag));
    woodland_json_obj_str(&tp, "drag_lock", woodland_tri_name(config->touchpad.drag_lock));
    woodland_json_obj_str(&tp, "dwt", woodland_tri_name(config->touchpad.dwt));
    woodland_json_obj_str(&tp, "click_method",
                          touchpad_click_method_name(config->touchpad.click_method));
    woodland_json_obj_str(&tp, "clickfinger_button_map",
                          touchpad_clickfinger_map_name(config->touchpad.clickfinger_button_map));
    woodland_json_obj_str(&tp, "middle_emulation",
                          woodland_tri_name(config->touchpad.middle_emulation));
    woodland_json_obj_str(&tp, "left_handed", woodland_tri_name(config->touchpad.left_handed));
    woodland_json_obj_str(&tp, "scroll_method",
                          touchpad_scroll_method_name(config->touchpad.scroll_method));
    woodland_json_obj_str(&tp, "send_events_mode",
                          touchpad_send_events_name(config->touchpad.send_events_mode));
    woodland_json_obj_close(&tp);

    /* cursor */
    woodland_json_obj_key(&root, "cursor");
    struct woodland_json_obj cur;
    woodland_json_obj_open(&cur, out);
    woodland_json_obj_str(&cur, "theme", config->cursor.theme);
    woodland_json_obj_int(&cur, "size", config->cursor.size);
    woodland_json_obj_close(&cur);

    /* effects */
    woodland_json_obj_key(&root, "effects");
    struct woodland_json_obj fx;
    woodland_json_obj_open(&fx, out);
    woodland_json_obj_bool(&fx, "enabled", config->effects.enabled);
    woodland_json_obj_bool(&fx, "blur", config->effects.blur);
    woodland_json_obj_bool(&fx, "blur_optimized", config->effects.blur_optimized);
    woodland_json_obj_int(&fx, "blur_passes", config->effects.blur_passes);
    woodland_json_obj_int(&fx, "blur_radius", config->effects.blur_radius);
    woodland_json_obj_int(&fx, "blur_noise_milli",
                          (long long)(config->effects.blur_noise * 1000.0 + 0.5));
    woodland_json_obj_int(&fx, "blur_brightness_milli",
                          (long long)(config->effects.blur_brightness * 1000.0 + 0.5));
    woodland_json_obj_int(&fx, "blur_contrast_milli",
                          (long long)(config->effects.blur_contrast * 1000.0 + 0.5));
    woodland_json_obj_int(&fx, "blur_saturation_milli",
                          (long long)(config->effects.blur_saturation * 1000.0 + 0.5));
    woodland_json_obj_int(&fx, "corner_radius", config->effects.corner_radius);
    woodland_json_obj_bool(&fx, "shadow", config->effects.shadow);
    woodland_json_obj_int(&fx, "shadow_radius", config->effects.shadow_radius);
    woodland_json_obj_int(&fx, "shadow_offset_x", config->effects.shadow_offset_x);
    woodland_json_obj_int(&fx, "shadow_offset_y", config->effects.shadow_offset_y);
    woodland_json_obj_int(&fx, "shadow_color", (long long)config->effects.shadow_color);
    woodland_json_obj_close(&fx);

    /*
     * appearance：treeland-appearance 的运行期值（含落盘到 appearance.json 的
     * 状态）。和文件里的键分开报，避免读的人以为这些是 config.toml 的键。
     */
    woodland_json_obj_key(&root, "appearance");
    struct woodland_json_obj ap;
    woodland_json_obj_open(&ap, out);
    woodland_json_obj_bool(&ap, "color_scheme_set", config->appearance.color_scheme_set);
    woodland_json_obj_str(&ap, "color_scheme", config->appearance.dark ? "dark" : "light");
    woodland_json_obj_bool(&ap, "accent_set", config->appearance.accent_set);
    woodland_json_obj_int(&ap, "accent_rgb", (long long)config->appearance.accent_rgb);
    woodland_json_obj_str(&ap, "icon_theme", config->appearance.icon_theme);
    woodland_json_obj_str(&ap, "monospace_font", config->appearance.monospace_font);
    woodland_json_obj_bool(&ap, "opacity_set", config->appearance.opacity_set);
    woodland_json_obj_bool(&ap, "antialias", config->appearance.antialias);
    woodland_json_obj_int(&ap, "hinting", (long long)config->appearance.hinting);
    woodland_json_obj_str(&ap, "hintstyle", config->appearance.hintstyle);
    woodland_json_obj_str(&ap, "rgba", config->appearance.rgba);
    woodland_json_obj_str(&ap, "lcdfilter", config->appearance.lcdfilter);
    woodland_json_obj_bool(&ap, "cursor_theme_core", config->cursor.theme_core);
    woodland_json_obj_int(&ap, "window_opacity_milli",
                          (long long)(config->appearance.window_opacity * 1000.0 + 0.5));
    woodland_json_obj_close(&ap);
    /* xwayland */
    woodland_json_obj_key(&root, "xwayland");
    struct woodland_json_obj xo;
    woodland_json_obj_open(&xo, out);
    const char *sf_str = "smart";
    if (config->xwayland.scale_filter == WOODLAND_SCALE_FILTER_NEAREST) {
        sf_str = "nearest";
    } else if (config->xwayland.scale_filter == WOODLAND_SCALE_FILTER_BILINEAR) {
        sf_str = "linear";
    }
    woodland_json_obj_str(&xo, "scale_filter", sf_str);
    woodland_json_obj_bool(&xo, "native_resolution", config->xwayland.native_resolution);
    woodland_json_obj_bool(&xo, "xsettings", config->xwayland.xsettings);
    woodland_json_obj_close(&xo);

    /* a11y */
    woodland_json_obj_key(&root, "a11y");
    struct woodland_json_obj ao;
    woodland_json_obj_open(&ao, out);
    woodland_json_obj_int(&ao, "magnifier_step", config->a11y.magnifier_step);
    woodland_json_obj_bool(&ao, "magnifier_animate", config->a11y.magnifier_animate);
    woodland_json_obj_close(&ao);


    /* outputs */
    woodland_json_obj_key(&root, "outputs");
    struct woodland_json_arr arr;
    woodland_json_arr_open(&arr, out);
    struct woodland_config_output_rule *rule;
    wl_list_for_each(rule, &config->output_rules, link)
    {
        woodland_json_arr_sep(&arr);
        struct woodland_json_obj ro;
        woodland_json_obj_open(&ro, out);
        woodland_json_obj_str(&ro, "name", rule->name);
        woodland_json_obj_str(&ro, "mode", rule->mode);
        woodland_json_obj_int(&ro, "scale_milli", (long long)(rule->scale * 1000.0));
        woodland_json_obj_bool(&ro, "auto_position", rule->auto_position);
        woodland_json_obj_int(&ro, "x", rule->x);
        woodland_json_obj_int(&ro, "y", rule->y);
        woodland_json_obj_bool(&ro, "enabled", rule->enabled);
        woodland_json_obj_close(&ro);
    }
    woodland_json_arr_close(&arr);
    woodland_json_obj_close(&root);
}
