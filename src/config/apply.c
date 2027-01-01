// SPDX-License-Identifier: GPL-2.0-only
#include "cursor.h"
#include "effect.h"
#include "magnifier.h"
#include "protocol_appearance.h"
#include "protocol_core.h"
#include "rule_apply.h"
#include "seat.h"
#include "ssd.h"
#include "toml.h"
#include "trace.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-util.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

static bool str_diff(const char *a, const char *b)
{
    if ((a != NULL) != (b != NULL)) {
        return true;
    }
    return a && b && strcmp(a, b) != 0;
}

static void apply_keyboard_config(struct woodland_server *server,
                                  const struct woodland_config_keyboard *kb_cfg)
{
    if (!server || !kb_cfg || !server->keyboards.next) {
        return;
    }
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) {
        return;
    }

    struct xkb_rule_names rules = {
        .rules = NULL,
        .model = kb_cfg->model,
        .layout = kb_cfg->layout,
        .variant = kb_cfg->variant,
        .options = kb_cfg->options,
    };

    struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (keymap) {
        struct woodland_keyboard *kb;
        wl_list_for_each(kb, &server->keyboards, link)
        {
            wlr_keyboard_set_keymap(kb->wlr_keyboard, keymap);
            wlr_keyboard_set_repeat_info(kb->wlr_keyboard, kb_cfg->repeat_rate,
                                         kb_cfg->repeat_delay);
        }
        xkb_keymap_unref(keymap);
    } else {
        wlr_log(WLR_ERROR, "config: failed to compile xkb keymap for layout=%s",
                kb_cfg->layout ? kb_cfg->layout : "default");
    }
    xkb_context_unref(ctx);
}

static void apply_ssd_config(struct woodland_server *server,
                             const struct woodland_config_decorations *ssd_cfg)
{
    if (!server || !server->views.next) {
        return;
    }
    struct woodland_view *view, *tmp;
    wl_list_for_each_safe(view, tmp, &server->views, link)
    {
        if (!ssd_cfg->enabled) {
            if (view->ssd) {
                woodland_ssd_destroy(view);
            }
            continue;
        }
        if (!view->ssd) {
            /*
             * 建不建交给 sync_layout_decoration：平铺成员不画 SSD，在这里直接
             * 调 ssd_create 会给平铺窗口凭空长出一条标题栏。
             */
            woodland_view_sync_layout_decoration(view);
            continue;
        }
        /* 已存在的 SSD：颜色/字体/标题栏高度/图标主题可能都变了，统一重排。
         * 单靠 ssd_update() 不会重取字体与图标（它们有缓存键）。 */
        woodland_ssd_refresh(view);
    }
}

static void apply_cursor_config(struct woodland_server *server,
                                const struct woodland_config_cursor *cur_cfg)
{
    if (!server || !cur_cfg || !server->cursor) {
        return;
    }
    /* 主题与尺寸一起交给 cursor 模块：它先建新的、成了再拆旧的，主题名拼错
     * 也不会把管理器弄成 NULL（旧代码直接 destroy-then-create 有这个坑） */
    woodland_cursor_apply_theme(server, cur_cfg->theme, cur_cfg->size, NULL);
}

void woodland_config_apply(struct woodland_server *server, struct woodland_config *new_config)
{
    if (!server || !new_config) {
        return;
    }

    struct woodland_config *old_config = server->config;

    /* 1. general */
    if (!server->placement_specified) {
        server->placement_policy = new_config->general.placement_policy;
    }

    /* 2. keyboard */
    bool kb_changed = !old_config ||
                      (new_config->keyboard.repeat_rate != old_config->keyboard.repeat_rate) ||
                      (new_config->keyboard.repeat_delay != old_config->keyboard.repeat_delay) ||
                      str_diff(new_config->keyboard.layout, old_config->keyboard.layout) ||
                      str_diff(new_config->keyboard.variant, old_config->keyboard.variant) ||
                      str_diff(new_config->keyboard.options, old_config->keyboard.options) ||
                      str_diff(new_config->keyboard.model, old_config->keyboard.model);
    if (kb_changed) {
        apply_keyboard_config(server, &new_config->keyboard);
    }

    /* 3. ssd：几何（标题栏/边框/按钮）、颜色、字体，以及协议写进 config 的
     *    配色方案/强调色——它们渲染在 SSD 上，所以归在同一次刷新里 */
    bool ssd_changed =
        !old_config || (new_config->ssd.enabled != old_config->ssd.enabled) ||
        (new_config->ssd.titlebar_height != old_config->ssd.titlebar_height) ||
        (new_config->ssd.border_width != old_config->ssd.border_width) ||
        (new_config->ssd.button_width != old_config->ssd.button_width) ||
        (new_config->ssd.resize_grab_width != old_config->ssd.resize_grab_width) ||
        (new_config->ssd.colors_specified != old_config->ssd.colors_specified) ||
        str_diff(new_config->ssd.font, old_config->ssd.font) ||
        (new_config->ssd.active_title_color != old_config->ssd.active_title_color) ||
        (new_config->ssd.inactive_title_color != old_config->ssd.inactive_title_color) ||
        (new_config->ssd.active_border_color != old_config->ssd.active_border_color) ||
        (new_config->ssd.inactive_border_color != old_config->ssd.inactive_border_color) ||
        (new_config->appearance.color_scheme_set != old_config->appearance.color_scheme_set) ||
        (new_config->appearance.dark != old_config->appearance.dark) ||
        (new_config->appearance.accent_set != old_config->appearance.accent_set) ||
        (new_config->appearance.accent_rgb != old_config->appearance.accent_rgb) ||
        str_diff(new_config->appearance.icon_theme, old_config->appearance.icon_theme);

    if (ssd_changed) {
        apply_ssd_config(server, &new_config->ssd);
    }

    /* 4. cursor */
    bool cur_changed = !old_config || (new_config->cursor.size != old_config->cursor.size) ||
                       str_diff(new_config->cursor.theme, old_config->cursor.theme);

    if (cur_changed) {
        apply_cursor_config(server, &new_config->cursor);
    }

    /* 5. effects：圆角、模糊、阴影是运行期开关，改了要立刻重算（逐字段比较避免 padding 误判） */
    bool fx_changed =
        !old_config ||
        (new_config->effects.enabled != old_config->effects.enabled) ||
        (new_config->effects.blur != old_config->effects.blur) ||
        (new_config->effects.blur_optimized != old_config->effects.blur_optimized) ||
        (new_config->effects.blur_passes != old_config->effects.blur_passes) ||
        (new_config->effects.blur_radius != old_config->effects.blur_radius) ||
        (new_config->effects.blur_noise != old_config->effects.blur_noise) ||
        (new_config->effects.blur_brightness != old_config->effects.blur_brightness) ||
        (new_config->effects.blur_contrast != old_config->effects.blur_contrast) ||
        (new_config->effects.blur_saturation != old_config->effects.blur_saturation) ||
        (new_config->effects.corner_radius != old_config->effects.corner_radius) ||
        (new_config->effects.shadow != old_config->effects.shadow) ||
        (new_config->effects.shadow_radius != old_config->effects.shadow_radius) ||
        (new_config->effects.shadow_offset_x != old_config->effects.shadow_offset_x) ||
        (new_config->effects.shadow_offset_y != old_config->effects.shadow_offset_y) ||
        (new_config->effects.shadow_color != old_config->effects.shadow_color);

    /* 6. xwayland */
    bool xwl_changed = !old_config ||
                       (new_config->xwayland.scale_filter != old_config->xwayland.scale_filter) ||
                       (new_config->xwayland.native_resolution != old_config->xwayland.native_resolution) ||
                       (new_config->xwayland.xsettings != old_config->xwayland.xsettings) ||
                       (new_config->appearance.antialias != old_config->appearance.antialias) ||
                       (new_config->appearance.hinting != old_config->appearance.hinting) ||
                       str_diff(new_config->appearance.hintstyle,
                                old_config->appearance.hintstyle) ||
                       str_diff(new_config->appearance.rgba, old_config->appearance.rgba) ||
                       str_diff(new_config->appearance.lcdfilter,
                                old_config->appearance.lcdfilter) ||
                       (new_config->cursor.theme_core != old_config->cursor.theme_core);
    /* 6b. a11y（放大镜）：只改 step/animate，不打断进行中的动画 */
    bool a11y_changed = !old_config ||
                        (new_config->a11y.magnifier_step != old_config->a11y.magnifier_step) ||
                        (new_config->a11y.magnifier_animate != old_config->a11y.magnifier_animate);
    /* 7. 记入决策轨迹 */
    woodland_trace_add("cfg_apply", 0,
                       "path=%s placement=%s kb_changed=%d ssd_changed=%d fx_changed=%d",
                       new_config->loaded_path ? new_config->loaded_path : "defaults",
                       woodland_placement_policy_name(server->placement_policy), kb_changed,
                       ssd_changed, fx_changed);

    /* 8. 替换配置指针并销毁旧配置 */
    server->config = new_config;

    /*
     * 窗口规则：rule_set 借用 config 里摊平的数组，不拥有它。所以必须先让它指向
     * 新 config，再销毁旧 config——顺序反了 rule_set 就悬空在已释放的内存上。
     * 零条规则是合法状态（引擎判 count == 0 直接返回），这里置空即可。
     */
    woodland_rule_set_init(&server->rule_set, new_config->flat_rules, new_config->nwindow_rules);

    if (old_config) {
        woodland_config_destroy(old_config);
    }

    /*
     * 已映射的窗口按新规则重求值。只有持续属性会被重新应用：一次性动作
     * （geometry / center / workspace / output）没有 apply 路径，已经摆好的窗口
     * 不会被热重载挪走。未映射的窗口 first_map 时自会求值，这里不碰。
     *
     * 必须先快照再遍历：重求值可能触发 always_on_top 变化，view_raise() 会把
     * 当前节点及其父/子窗口链从 server->views 摘下重插到别处（focus_fallback 也可能
     * 抬升其他窗口）。即使使用 wl_list_for_each_safe，也只缓存了单一 tmp 节点；
     * 若未访问的节点（如子窗口）被提前移走，仍可能跳过或重复访问（同 focus.c:view_raise()）。
     */
    if (server->views.next && !wl_list_empty(&server->views)) {
        struct wl_array snapshot;
        wl_array_init(&snapshot);
        struct woodland_view *rv;
        wl_list_for_each(rv, &server->views, link)
        {
            if (!rv->mapped || rv->destroying) {
                continue;
            }
            struct woodland_view **entry = wl_array_add(&snapshot, sizeof(*entry));
            if (entry) {
                *entry = rv;
            }
        }
        struct woodland_view **slot;
        wl_array_for_each(slot, &snapshot)
        {
            if ((*slot)->mapped && !(*slot)->destroying) {
                woodland_view_rules_reeval(*slot);
            }
        }
        wl_array_release(&snapshot);
    }

    /*
     * 9. effects 放在替换之后：woodland_effect_update 读的是 server->config，
     *    先换指针再重画，否则用的还是旧开关。能力位也要重播一次——客户端只在
     *    bind 时问过一次"你会不会模糊"。
     */
    if (fx_changed) {
        woodland_effect_apply_scene_config(server);
        struct woodland_view *view;
        wl_list_for_each(view, &server->views, link)
        {
            woodland_effect_update(view);
        }
        woodland_protocol_refresh_background_effect(server);
    }

    /* override-redirect 窗口不在 server->views 里，也由它先同步 xwl_map / xwl_outputs */
    if (xwl_changed && server->hooks.xwayland &&
        server->hooks.xwayland->refresh_unmanaged_filters) {
        server->hooks.xwayland->refresh_unmanaged_filters(server);
    }
    if (xwl_changed && server->views.next && server->hooks.xwayland &&
        server->hooks.xwayland->update_scale_filter) {
        struct woodland_view *view;
        wl_list_for_each(view, &server->views, link)
        {
            if (view->type == WOODLAND_VIEW_XWAYLAND) {
                server->hooks.xwayland->update_scale_filter(view);
            }
        }
    }

    if (a11y_changed) {
        woodland_magnifier_apply_config(server, new_config->a11y.magnifier_step,
                                        new_config->a11y.magnifier_animate);
    }

    /*
     * 10. 外观观测者补一次全量。
     *
     * 文件重载会把 treeland-appearance-manager 写进去的运行期值一起重置
     * （文件是持久化来源，协议只改"此刻"），订阅了 treeland-appearance 的
     * 客户端必须收到变化——否则控制中心那边显示的还是它刚才设的深色，
     * 而合成器已经回到文件里的浅色。
     */
    woodland_protocol_refresh_appearance(server);
}

bool woodland_config_reload(struct woodland_server *server)
{
    if (!server) {
        return false;
    }
    char *allocated_path = NULL;
    const char *path = server->config ? server->config->loaded_path : NULL;
    if (!path) {
        allocated_path = woodland_config_resolve_path(server->config_path);
        path = allocated_path;
    }
    if (!path || access(path, R_OK) != 0) {
        wlr_log(WLR_INFO, "config: reload: no valid file path to reload");
        free(allocated_path);
        return false;
    }

    FILE *f = fopen(path, "rb");
    if (!f) {
        wlr_log(WLR_ERROR, "config: reload failed: cannot open %s: %s", path, strerror(errno));
        free(allocated_path);
        return false;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        free(allocated_path);
        return false;
    }
    long size = ftell(f);
    if (size < 0 || (unsigned long)size > TOML_MAX_INPUT_BYTES) {
        if (size >= 0) {
            wlr_log(WLR_ERROR,
                    "config: reload failed: %s exceeds maximum size (%d bytes) "
                    "(keeping current config)",
                    path, TOML_MAX_INPUT_BYTES);
        }
        fclose(f);
        free(allocated_path);
        return false;
    }
    rewind(f);

    char *buf = malloc(size + 1);
    if (!buf) {
        fclose(f);
        free(allocated_path);
        return false;
    }

    size_t read_bytes = fread(buf, 1, size, f);
    fclose(f);
    buf[read_bytes] = '\0';

    /* Phase 1: 语法与结构校验（若有语法错误，拒绝更新并保护当前状态） */
    char errbuf[256] = {0};
    struct toml_doc *doc = toml_parse(buf, errbuf, sizeof(errbuf));
    if (!doc) {
        wlr_log(WLR_ERROR, "config: reload failed: syntax error in %s: %s (keeping current config)",
                path, errbuf);
        free(buf);
        free(allocated_path);
        return false;
    }
    toml_free(doc);

    /* Phase 2: 解析并热应用 */
    struct woodland_config *new_cfg = woodland_config_parse_string(buf, read_bytes, path);
    free(buf);
    if (!new_cfg) {
        free(allocated_path);
        return false;
    }
    new_cfg->loaded_path = strdup(path);
    /* treeland-appearance 的设置独立持久化，config.toml 不再含同名字段；
     * 重载后外观必须从 appearance.json 恢复，而不是回到默认。 */
    woodland_config_appearance_overlay(new_cfg);

    woodland_config_apply(server, new_cfg);
    wlr_log(WLR_INFO, "config: reloaded successfully from %s",
            new_cfg->loaded_path ? new_cfg->loaded_path : "(unknown)");
    free(allocated_path);
    return true;
}
