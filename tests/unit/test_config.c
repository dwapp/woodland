// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "layout.h"
#include "magnifier.h"
#include "placement.h"
#include "util/json.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"
#include "../../src/config/toml.h"

static void test_default_config(void)
{
    struct woodland_config *cfg = woodland_config_create_default();
    assert(cfg != NULL);
    assert(cfg->loaded_path == NULL);

    assert(cfg->general.placement_policy == WOODLAND_PLACE_CASCADE);
    assert(cfg->general.workspace_count == 10);
    assert(!cfg->general.focus_follows_mouse);
    assert(cfg->general.snap_distance == 20);
    assert(!cfg->general.allow_tearing);
    assert(cfg->general.snap_preview);
    /* 预览样式：天蓝、边框 75% alpha、填充 25%、边框 2px */
    assert(cfg->general.snap_preview_color == 0xBF0080FF);
    assert(!cfg->general.snap_preview_color_specified);
    assert(cfg->general.snap_preview_opacity == 0.25);
    assert(cfg->general.snap_preview_border_width == 2);

    assert(cfg->ssd.enabled);
    assert(cfg->ssd.titlebar_height == 32);
    assert(cfg->ssd.border_width == 1);
    assert(cfg->ssd.button_width == 32);
    assert(cfg->ssd.resize_grab_width == 8);
    assert(strcmp(cfg->ssd.font, "sans 10") == 0);
    assert(cfg->ssd.active_title_color == 0xFFF4F4F4);
    assert(cfg->ssd.inactive_title_color == 0xFFF9F9F9);

    assert(cfg->keyboard.layout == NULL);
    assert(cfg->keyboard.repeat_rate == 25);
    assert(cfg->keyboard.repeat_delay == 600);

    assert(!cfg->touchpad.tap_to_click);
    assert(!cfg->touchpad.natural_scroll);
    assert(cfg->touchpad.accel_speed == 0.0);
    assert(strcmp(cfg->touchpad.accel_profile, "adaptive") == 0);
    /* 扩展项默认不配置，保持 libinput 设备默认值 */
    assert(cfg->touchpad.tap_button_map == WOODLAND_TOUCHPAD_TAP_MAP_UNSET);
    assert(cfg->touchpad.tap_and_drag == WOODLAND_TRI_UNSET);
    assert(cfg->touchpad.drag_lock == WOODLAND_TRI_UNSET);
    assert(cfg->touchpad.dwt == WOODLAND_TRI_UNSET);
    assert(cfg->touchpad.click_method == WOODLAND_TOUCHPAD_CLICK_METHOD_UNSET);
    assert(cfg->touchpad.clickfinger_button_map == WOODLAND_TOUCHPAD_CLICKFINGER_MAP_UNSET);
    assert(cfg->touchpad.middle_emulation == WOODLAND_TRI_UNSET);
    assert(cfg->touchpad.left_handed == WOODLAND_TRI_UNSET);
    assert(cfg->touchpad.scroll_method == WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET);
    assert(cfg->touchpad.send_events_mode == WOODLAND_TOUCHPAD_SEND_EVENTS_UNSET);

    assert(strcmp(cfg->cursor.theme, "default") == 0);
    assert(cfg->cursor.size == 24);

    /* 特效是运行期开关：默认开着，用户想关才关 */
    assert(cfg->effects.enabled);
    assert(cfg->effects.blur);
    assert(!cfg->effects.blur_optimized);
    assert(cfg->effects.blur_passes == 3);
    assert(cfg->effects.blur_radius == 5);
    assert(cfg->effects.corner_radius == 4);
    assert(!cfg->effects.shadow);
    assert(cfg->effects.shadow_radius == 20);
    assert(cfg->effects.shadow_offset_y == 4);
    assert(wl_list_empty(&cfg->output_rules));
    assert(cfg->xwayland.scale_filter == WOODLAND_SCALE_FILTER_SMART);
    assert(cfg->xwayland.native_resolution);
    assert(cfg->xwayland.xsettings);
    assert(cfg->a11y.magnifier_step == WOODLAND_MAGNIFIER_STEP_DEFAULT);
    assert(cfg->a11y.magnifier_animate);

    woodland_config_destroy(cfg);
}

static void test_parse_valid_toml(void)
{
    const char *toml = "# Global config comment\n"
                       "[general]\n"
                       "placement_policy = \"center\"\n"
                       "workspace_count = 8\n"
                       "default_layout = \"monocle\"\n"
                       "focus_policy = \"sloppy\"\n"
                       "snap_distance = 35\n"
                       "allow_tearing = true\n"
                       "snap_preview = false\n"
                       "snap_preview_color = \"#12345678\"\n"
                       "snap_preview_opacity = 0.5\n"
                       "snap_preview_border_width = 4\n"
                       "\n"
                       "[decorations]\n"
                       "enabled = false\n"
                       "border_width = 2\n"
                       "button_width = 28\n"
                       "active_title_color = \"#123456\"\n"
                       "inactive_title_color = \"#654321\"\n"
                       "\n"
                       "[input.keyboard]\n"
                       "layout = \"us,fr\"\n"
                       "variant = \",dvorak\"\n"
                       "options = \"grp:alt_shift_toggle\"\n"
                       "model = \"pc105\"\n"
                       "repeat_rate = 35\n"
                       "repeat_delay = 450\n"
                       "\n"
                       "[input.touchpad]\n"
                       "tap_to_click = true\n"
                       "natural_scroll = true\n"
                       "accel_speed = 0.5\n"
                       "accel_profile = \"flat\"\n"
                       "tap_button_map = \"lmr\"\n"
                       "tap_and_drag = true\n"
                       "drag_lock = false\n"
                       "dwt = true\n"
                       "click_method = \"clickfinger\"\n"
                       "clickfinger_button_map = \"lrm\"\n"
                       "middle_emulation = true\n"
                       "left_handed = false\n"
                       "scroll_method = \"twofinger\"\n"
                       "send_events_mode = \"disabled_on_external_mouse\"\n"
                       "\n"
                       "[cursor]\n"
                       "# theme / size 已迁移到 appearance.json，这里不再解析\n"
                       "\n"
                       "[effects]\n"
                       "enabled = true\n"
                       "blur = true\n"
                       "shadow = true\n"
                       "blur_optimized = true\n"
                       "blur_passes = 4\n"
                       "blur_radius = 8\n"
                       "shadow_radius = 25\n"
                       "shadow_offset_y = 6\n"
                       "\n"
                       "[[output]]\n"
                       "name = \"eDP-1\"\n"
                       "mode = \"1920x1080@60Hz\"\n"
                       "scale = 1.25\n"
                       "position = [0, 100]\n"
                       "transform = \"90\"\n"
                       "enabled = true\n"
                       "\n"
                       "[[output]]\n"
                       "name = \"*\"\n"
                       "scale = 2.0\n"
                       "position = \"auto\"\n"
                       "enabled = false\n"
                       "\n"
                       "[xwayland]\n"
                       "scale_filter = \"nearest\"\n"
                       "\n"
                       "[a11y]\n"
                       "magnifier_step = 150\n"
                       "magnifier_animate = false\n";

    struct woodland_config *cfg = woodland_config_parse_string(toml, strlen(toml), "test_valid");
    assert(cfg != NULL);

    assert(cfg->general.placement_policy == WOODLAND_PLACE_CENTER);
    assert(cfg->general.placement_specified);
    assert(cfg->general.workspace_count == 8);
    assert(cfg->general.default_layout == WOODLAND_LAYOUT_MONOCLE);
    assert(cfg->general.focus_follows_mouse);
    assert(cfg->general.snap_distance == 35);
    assert(cfg->general.allow_tearing);
    assert(!cfg->general.snap_preview);
    /* #RRGGBBAA：文件里 alpha 在最后，落进结构体时按 0xAARRGGBB 存放
     * （与 decorations 的 *_color 同一口径） */
    assert(cfg->general.snap_preview_color == 0x78123456);
    assert(cfg->general.snap_preview_color_specified);
    assert(cfg->general.snap_preview_opacity == 0.5);
    assert(cfg->general.snap_preview_border_width == 4);

    assert(!cfg->ssd.enabled);
    assert(cfg->ssd.titlebar_height == 32); /* 已迁移到 appearance.json */
    assert(cfg->ssd.border_width == 2);
    assert(cfg->ssd.button_width == 28);
    assert(strcmp(cfg->ssd.font, "sans 10") == 0); /* 已迁移到 appearance.json */
    assert(cfg->ssd.active_title_color == 0xFF123456);
    assert(cfg->ssd.inactive_title_color == 0xFF654321);

    assert(strcmp(cfg->keyboard.layout, "us,fr") == 0);
    assert(strcmp(cfg->keyboard.variant, ",dvorak") == 0);
    assert(strcmp(cfg->keyboard.options, "grp:alt_shift_toggle") == 0);
    assert(strcmp(cfg->keyboard.model, "pc105") == 0);
    assert(cfg->keyboard.repeat_rate == 35);
    assert(cfg->keyboard.repeat_delay == 450);

    assert(cfg->touchpad.tap_to_click);
    assert(cfg->touchpad.natural_scroll);
    assert(cfg->touchpad.accel_speed == 0.5);
    assert(strcmp(cfg->touchpad.accel_profile, "flat") == 0);
    assert(cfg->touchpad.tap_button_map == WOODLAND_TOUCHPAD_TAP_MAP_LMR);
    assert(cfg->touchpad.tap_and_drag == WOODLAND_TRI_TRUE);
    assert(cfg->touchpad.drag_lock == WOODLAND_TRI_FALSE);
    assert(cfg->touchpad.dwt == WOODLAND_TRI_TRUE);
    assert(cfg->touchpad.click_method == WOODLAND_TOUCHPAD_CLICK_METHOD_CLICKFINGER);
    assert(cfg->touchpad.clickfinger_button_map == WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LRM);
    assert(cfg->touchpad.middle_emulation == WOODLAND_TRI_TRUE);
    assert(cfg->touchpad.left_handed == WOODLAND_TRI_FALSE);
    assert(cfg->touchpad.scroll_method == WOODLAND_TOUCHPAD_SCROLL_METHOD_2FG);
    assert(cfg->touchpad.send_events_mode == WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE);

    assert(strcmp(cfg->cursor.theme, "default") == 0); /* 已迁移到 appearance.json */
    assert(cfg->cursor.size == 24);                      /* 已迁移到 appearance.json */

    assert(cfg->effects.enabled);
    assert(cfg->effects.blur);
    assert(cfg->effects.corner_radius == 4); /* 已迁移到 appearance.json */
    assert(cfg->effects.shadow);
    assert(cfg->effects.blur_optimized);
    assert(cfg->effects.blur_passes == 4);
    assert(cfg->effects.blur_radius == 8);
    assert(cfg->effects.shadow_radius == 25);
    assert(cfg->effects.shadow_offset_y == 6);

    assert(cfg->xwayland.scale_filter == WOODLAND_SCALE_FILTER_NEAREST);
    assert(cfg->a11y.magnifier_step == 150);
    assert(!cfg->a11y.magnifier_animate);
    /* 验证输出规则 */
    assert(wl_list_length(&cfg->output_rules) == 2);
    struct woodland_config_output_rule *r1 = wl_container_of(cfg->output_rules.next, r1, link);
    assert(strcmp(r1->name, "eDP-1") == 0);
    assert(strcmp(r1->mode, "1920x1080@60Hz") == 0);
    assert(r1->scale == 1.25);
    assert(!r1->auto_position);
    assert(r1->x == 0 && r1->y == 100);
    assert(r1->transform == WL_OUTPUT_TRANSFORM_90);
    assert(r1->enabled);

    struct woodland_config_output_rule *r2 = wl_container_of(r1->link.next, r2, link);
    assert(strcmp(r2->name, "*") == 0);
    assert(r2->scale == 2.0);
    assert(r2->auto_position);
    assert(!r2->enabled);

    woodland_config_destroy(cfg);
}
static void test_xwayland_config(void)
{
    const char *toml_smart = "[xwayland]\nscale_filter = \"smart\"\n";
    struct woodland_config *c1 = woodland_config_parse_string(toml_smart, strlen(toml_smart), "t1");
    assert(c1 && c1->xwayland.scale_filter == WOODLAND_SCALE_FILTER_SMART);
    woodland_config_destroy(c1);

    const char *toml_linear = "[xwayland]\nscale_filter = \"linear\"\n";
    struct woodland_config *c2 = woodland_config_parse_string(toml_linear, strlen(toml_linear), "t2");
    assert(c2 && c2->xwayland.scale_filter == WOODLAND_SCALE_FILTER_BILINEAR);
    woodland_config_destroy(c2);

    const char *toml_bilinear = "[xwayland]\nscale_filter = \"bilinear\"\n";
    struct woodland_config *c3 = woodland_config_parse_string(toml_bilinear, strlen(toml_bilinear), "t3");
    assert(c3 && c3->xwayland.scale_filter == WOODLAND_SCALE_FILTER_BILINEAR);
    woodland_config_destroy(c3);

    const char *toml_nearest = "[xwayland]\nscale_filter = \"nearest\"\n"
                               "native_resolution = false\nxsettings = false\n";
    struct woodland_config *c4 = woodland_config_parse_string(toml_nearest, strlen(toml_nearest), "t4");
    assert(c4 && c4->xwayland.scale_filter == WOODLAND_SCALE_FILTER_NEAREST);
    assert(!c4->xwayland.native_resolution);
    assert(!c4->xwayland.xsettings);

    struct woodland_json j;
    woodland_json_init(&j);
    woodland_config_dump_json(c4, &j);
    assert(woodland_json_ok(&j));
    const char *js = woodland_json_data(&j);
    assert(strstr(js, "\"native_resolution\":false") != NULL);
    assert(strstr(js, "\"xsettings\":false") != NULL);
    woodland_json_finish(&j);
    woodland_config_destroy(c4);

    const char *toml_native = "[xwayland]\nnative_resolution = true\nxsettings = true\n";
    struct woodland_config *c5 = woodland_config_parse_string(toml_native, strlen(toml_native), "t5");
    assert(c5 && c5->xwayland.native_resolution);
    assert(c5->xwayland.xsettings);
    woodland_config_destroy(c5);
}


static void test_malformed_fallback(void)
{
    const char *bad_toml = "[general\n"
                           "placement_policy = == 12345\n";

    /* 语法错误不得崩溃，回退至内置默认配置 */
    struct woodland_config *cfg =
        woodland_config_parse_string(bad_toml, strlen(bad_toml), "bad_test");
    assert(cfg != NULL);
    assert(cfg->general.placement_policy == WOODLAND_PLACE_CASCADE);
    assert(cfg->general.workspace_count == 10);
    assert(cfg->ssd.titlebar_height == 32);
    woodland_config_destroy(cfg);
}

static void test_boundary_clamping(void)
{
    const char *toml = "[general]\n"
                       "workspace_count = 9999\n"
                       "snap_distance = -10\n"
                       "snap_preview_color = \"nonsense\"\n"
                       "snap_preview_opacity = 5.0\n"
                       "snap_preview_border_width = 999\n"
                       "[decorations]\n"
                       "titlebar_height = -5\n"
                       "border_width = 1000\n"
                       "[input.touchpad]\n"
                       "accel_speed = 5.0\n";

    struct woodland_config *cfg = woodland_config_parse_string(toml, strlen(toml), "clamp_test");
    assert(cfg != NULL);
    /* 超出 1..12 范围被忽略，保留默认 10 */
    assert(cfg->general.workspace_count == 10);
    /* 负数被忽略，保留默认 20 */
    assert(cfg->general.snap_distance == 20);
    /* 颜色写错 = 没写（不能既改色又装作"用户指定过"）；超范围的不透明度
     * 与边框宽度一律忽略，保留默认 0.25 / 2 */
    assert(cfg->general.snap_preview_color == 0xBF0080FF);
    assert(!cfg->general.snap_preview_color_specified);
    assert(cfg->general.snap_preview_opacity == 0.25);
    assert(cfg->general.snap_preview_border_width == 2);
    /* titlebar_height 已迁移到 appearance.json，这里即使写了 -5 也直接不解析；
     * 非法 border_width 被忽略，保留默认 1 */
    assert(cfg->ssd.titlebar_height == 32);
    assert(cfg->ssd.border_width == 1);
    /* 加速敏感度限制在 [-1.0, 1.0] */
    assert(cfg->touchpad.accel_speed == 1.0);

    woodland_config_destroy(cfg);
}
static void test_invalid_syntax_checks(void)
{
    /* 未知转义字符测试 */
    const char *bad_escape = "[general]\nplacement_policy = \"\\q\"\n";
    struct woodland_config *cfg1 =
        woodland_config_parse_string(bad_escape, strlen(bad_escape), "bad_escape");
    assert(cfg1 != NULL);
    assert(!cfg1->general.placement_specified);
    woodland_config_destroy(cfg1);

    /* Section 头部后跟随非法字符 */
    const char *bad_header1 = "[general] unexpected\nworkspace_count = 5\n";
    struct woodland_config *cfg2 =
        woodland_config_parse_string(bad_header1, strlen(bad_header1), "bad_header1");
    assert(cfg2 != NULL);
    assert(cfg2->general.workspace_count == 10);
    woodland_config_destroy(cfg2);

    /* 数组表头部后跟随非法字符 */
    const char *bad_header2 = "[[output]] trailing\nname = \"eDP-1\"\n";
    struct woodland_config *cfg3 =
        woodland_config_parse_string(bad_header2, strlen(bad_header2), "bad_header2");
    assert(cfg3 != NULL);
    assert(wl_list_empty(&cfg3->output_rules));
    woodland_config_destroy(cfg3);

    /* 非 NUL 结尾的有界缓冲区解析 */
    char bounded_buf[128];
    const char *valid_snippet = "[general]\nplacement_policy = \"center\"\n";
    size_t snippet_len = strlen(valid_snippet);
    memcpy(bounded_buf, valid_snippet, snippet_len);
    memset(bounded_buf + snippet_len, 'X', sizeof(bounded_buf) - snippet_len);
    struct woodland_config *cfg4 =
        woodland_config_parse_string(bounded_buf, snippet_len, "bounded");
    assert(cfg4 != NULL);
    assert(cfg4->general.placement_policy == WOODLAND_PLACE_CENTER);
    woodland_config_destroy(cfg4);
}

static struct woodland_config *parse_anim(const char *toml)
{
    struct woodland_config *c = woodland_config_parse_string(toml, strlen(toml), "t_anim");
    assert(c);
    return c;
}

/* [animation]：全局时长的继承不依赖子表是否存在（review #141） */
static void test_animation_config(void)
{
    struct woodland_config *c;

    /* 没有 [animation]：全部内置默认 */
    c = parse_anim("");
    assert(c->animation.enabled && c->animation.duration_ms == 160);
    assert(c->animation.open.duration_ms == 120 && c->animation.close.duration_ms == 140);
    assert(c->animation.geometry.duration_ms == 180 && c->animation.workspace.duration_ms == 200);
    woodland_config_destroy(c);

    /* 只写全局 0、不写任何子表：各事件都应为 0（原先 open 仍是 120） */
    c = parse_anim("[animation]\nduration_ms = 0\n");
    assert(c->animation.open.duration_ms == 0 && c->animation.close.duration_ms == 0);
    assert(c->animation.geometry.duration_ms == 0 && c->animation.workspace.duration_ms == 0);
    woodland_config_destroy(c);

    /* 显式写成与内置默认相同的 160：也必须生效（原先被当作"没写"） */
    c = parse_anim("[animation]\nduration_ms = 160\n[animation.open]\nenabled = true\n");
    assert(c->animation.open.duration_ms == 160);
    assert(c->animation.close.duration_ms == 160);
    woodland_config_destroy(c);

    /* 子表显式时长覆盖全局，其余事件仍跟随全局 */
    c = parse_anim("[animation]\nduration_ms = 300\n[animation.open]\nduration_ms = 50\n");
    assert(c->animation.open.duration_ms == 50);
    assert(c->animation.close.duration_ms == 300 && c->animation.geometry.duration_ms == 300);
    woodland_config_destroy(c);

    /* 只写子表、不写全局：其余事件保持各自内置默认 */
    c = parse_anim("[animation.open]\nduration_ms = 77\n");
    assert(c->animation.open.duration_ms == 77 && c->animation.close.duration_ms == 140);
    woodland_config_destroy(c);

    /* 越界时长被忽略、保留原值 */
    c = parse_anim("[animation]\nduration_ms = 5000\n[animation.open]\nduration_ms = -1\n");
    assert(c->animation.duration_ms == 160 && c->animation.open.duration_ms == 120);
    woodland_config_destroy(c);

    /* 类型不对（字符串/浮点）的时长不算显式给出：各事件保持内置默认（review #141） */
    c = parse_anim("[animation]\nduration_ms = \"300\"\n");
    assert(c->animation.duration_ms == 160 && c->animation.open.duration_ms == 120);
    assert(c->animation.close.duration_ms == 140);
    woodland_config_destroy(c);
    c = parse_anim("[animation.open]\nduration_ms = 12.5\n");
    assert(c->animation.open.duration_ms == 120);
    woodland_config_destroy(c);

    /* 总开关与曲线 */
    c = parse_anim("[animation]\nenabled = false\ncurve = \"linear\"\n");
    assert(!c->animation.enabled && c->animation.curve.kind == WOODLAND_ANIM_LINEAR);
    woodland_config_destroy(c);
    c = parse_anim("[animation]\ncurve = \"nonsense\"\n");
    assert(c->animation.curve.kind == WOODLAND_ANIM_EASE_OUT_CUBIC); /* 非法曲线保留默认 */
    woodland_config_destroy(c);
}

static void test_json_dump(void)
{
    struct woodland_config *cfg = woodland_config_create_default();
    assert(cfg != NULL);

    struct woodland_json json;
    woodland_json_init(&json);
    woodland_config_dump_json(cfg, &json);
    assert(woodland_json_ok(&json));

    const char *data = woodland_json_data(&json);
    assert(strstr(data, "\"general\":") != NULL);
    assert(strstr(data, "\"placement_policy\":\"cascade\"") != NULL);
    assert(strstr(data, "\"workspace_count\":10") != NULL);
    assert(strstr(data, "\"decorations\":") != NULL);
    assert(strstr(data, "\"titlebar_height\":32") != NULL);
    /* 预览样式也要能被 wctl get_config 看到（颜色 0xAARRGGBB、不透明度毫值） */
    assert(strstr(data, "\"snap_preview_color\":3204481279") != NULL);
    assert(strstr(data, "\"snap_preview_opacity_milli\":250") != NULL);
    assert(strstr(data, "\"keyboard\":") != NULL);
    assert(strstr(data, "\"touchpad\":") != NULL);
    assert(strstr(data, "\"tap_button_map\":\"unset\"") != NULL);
    assert(strstr(data, "\"tap_and_drag\":\"unset\"") != NULL);
    assert(strstr(data, "\"drag_lock\":\"unset\"") != NULL);
    assert(strstr(data, "\"dwt\":\"unset\"") != NULL);
    assert(strstr(data, "\"click_method\":\"unset\"") != NULL);
    assert(strstr(data, "\"middle_emulation\":\"unset\"") != NULL);
    assert(strstr(data, "\"left_handed\":\"unset\"") != NULL);
    assert(strstr(data, "\"scroll_method\":\"unset\"") != NULL);
    assert(strstr(data, "\"send_events_mode\":\"unset\"") != NULL);
    assert(strstr(data, "\"cursor\":") != NULL);
    assert(strstr(data, "\"active_border_color\":") != NULL);
    assert(strstr(data, "\"inactive_border_color\":") != NULL);
    assert(strstr(data, "\"native_resolution\":true") != NULL);
    assert(strstr(data, "\"xsettings\":true") != NULL);
    woodland_json_finish(&json);
    woodland_config_destroy(cfg);
}

static void test_touchpad_extended_config(void)
{
    const char *toml = "[input.touchpad]\n"
                       "tap_button_map = \"lrm\"\n"
                       "tap_and_drag = false\n"
                       "drag_lock = true\n"
                       "dwt = false\n"
                       "click_method = \"button_areas\"\n"
                       "clickfinger_button_map = \"lmr\"\n"
                       "middle_emulation = false\n"
                       "left_handed = true\n"
                       "scroll_method = \"edge\"\n"
                       "send_events_mode = \"disabled\"\n";
    struct woodland_config *cfg =
        woodland_config_parse_string(toml, strlen(toml), "touchpad_ext");
    assert(cfg != NULL);
    assert(cfg->touchpad.tap_button_map == WOODLAND_TOUCHPAD_TAP_MAP_LRM);
    assert(cfg->touchpad.tap_and_drag == WOODLAND_TRI_FALSE);
    assert(cfg->touchpad.drag_lock == WOODLAND_TRI_TRUE);
    assert(cfg->touchpad.dwt == WOODLAND_TRI_FALSE);
    assert(cfg->touchpad.click_method == WOODLAND_TOUCHPAD_CLICK_METHOD_BUTTON_AREAS);
    assert(cfg->touchpad.clickfinger_button_map == WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LMR);
    assert(cfg->touchpad.middle_emulation == WOODLAND_TRI_FALSE);
    assert(cfg->touchpad.left_handed == WOODLAND_TRI_TRUE);
    assert(cfg->touchpad.scroll_method == WOODLAND_TOUCHPAD_SCROLL_METHOD_EDGE);
    assert(cfg->touchpad.send_events_mode == WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED);

    struct woodland_json json;
    woodland_json_init(&json);
    woodland_config_dump_json(cfg, &json);
    assert(woodland_json_ok(&json));
    const char *js = woodland_json_data(&json);
    assert(strstr(js, "\"tap_button_map\":\"lrm\"") != NULL);
    assert(strstr(js, "\"tap_and_drag\":\"false\"") != NULL);
    assert(strstr(js, "\"drag_lock\":\"true\"") != NULL);
    assert(strstr(js, "\"dwt\":\"false\"") != NULL);
    assert(strstr(js, "\"click_method\":\"button_areas\"") != NULL);
    assert(strstr(js, "\"clickfinger_button_map\":\"lmr\"") != NULL);
    assert(strstr(js, "\"middle_emulation\":\"false\"") != NULL);
    assert(strstr(js, "\"left_handed\":\"true\"") != NULL);
    assert(strstr(js, "\"scroll_method\":\"edge\"") != NULL);
    assert(strstr(js, "\"send_events_mode\":\"disabled\"") != NULL);
    woodland_json_finish(&json);
    woodland_config_destroy(cfg);

    /* 非法枚举值 / 类型错误一律忽略，保持 unset，不把设备改成奇怪状态 */
    const char *bad = "[input.touchpad]\n"
                      "tap_button_map = \"nope\"\n"
                      "tap_and_drag = \"yes\"\n"
                      "click_method = \"fancy\"\n"
                      "scroll_method = \"zoom\"\n"
                      "send_events_mode = \"sometimes\"\n"
                      "scroll_button = \"middle\"\n";
    struct woodland_config *c2 =
        woodland_config_parse_string(bad, strlen(bad), "touchpad_bad");
    assert(c2 != NULL);
    assert(c2->touchpad.tap_button_map == WOODLAND_TOUCHPAD_TAP_MAP_UNSET);
    assert(c2->touchpad.tap_and_drag == WOODLAND_TRI_UNSET);
    assert(c2->touchpad.click_method == WOODLAND_TOUCHPAD_CLICK_METHOD_UNSET);
    assert(c2->touchpad.scroll_method == WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET);
    assert(c2->touchpad.send_events_mode == WOODLAND_TOUCHPAD_SEND_EVENTS_UNSET);
    woodland_config_destroy(c2);

    /*
     * 触摸板不支持按钮滚动：libinput 的触摸板只报 2FG / EDGE（实测
     * ELAN06FA scroll_get_methods() == 0x3）。旧实现会把 onbutton 写进
     * 配置却永远被能力检查跳过，等于提供一个假装存在的选项。
     * 现在 onbutton / scroll_button 一律视为非法值：保留 unset 并记 ERROR。
     */
    const char *onbutton = "[input.touchpad]\n"
                           "scroll_method = \"onbutton\"\n"
                           "scroll_button = 274\n";
    struct woodland_config *c3 =
        woodland_config_parse_string(onbutton, strlen(onbutton), "touchpad_onbutton");
    assert(c3 != NULL);
    assert(c3->touchpad.scroll_method == WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET);
    woodland_config_destroy(c3);
}

static void test_hot_reload_file(void)
{
    char tmppath[] = "/tmp/woodland_test_config_XXXXXX";
    int fd = mkstemp(tmppath);
    assert(fd >= 0);

    const char *init_content = "[general]\n"
                               "placement_policy = \"cursor\"\n"
                               "workspace_count = 5\n";
    assert(write(fd, init_content, strlen(init_content)) == (ssize_t)strlen(init_content));
    close(fd);

    /* 首次装载 */
    struct woodland_config *cfg = woodland_config_load(tmppath);
    assert(cfg != NULL);
    assert(cfg->loaded_path != NULL);
    assert(strcmp(cfg->loaded_path, tmppath) == 0);
    assert(cfg->general.placement_policy == WOODLAND_PLACE_CURSOR);
    assert(cfg->general.workspace_count == 5);

    /* 模拟服务端持有配置 */
    struct woodland_server server = {0};
    wl_list_init(&server.keyboards);
    wl_list_init(&server.views);
    woodland_config_apply(&server, cfg);
    assert(server.config == cfg);
    assert(server.placement_policy == WOODLAND_PLACE_CURSOR);

    /* 修改文件内容 */
    FILE *f = fopen(tmppath, "wb");
    assert(f != NULL);
    const char *updated_content = "[general]\n"
                                  "placement_policy = \"autoplace\"\n"
                                  "workspace_count = 7\n";
    assert(fwrite(updated_content, 1, strlen(updated_content), f) == strlen(updated_content));
    fclose(f);

    /* 热重载 */
    bool reloaded = woodland_config_reload(&server);
    assert(reloaded);
    assert(server.config != NULL);
    assert(server.config->general.placement_policy == WOODLAND_PLACE_AUTOPLACE);
    assert(server.config->general.workspace_count == 7);
    assert(server.placement_policy == WOODLAND_PLACE_AUTOPLACE);

    /* 写入语法错误内容：验证 Phase 1 拒绝破坏当前状态 */
    f = fopen(tmppath, "wb");
    assert(f != NULL);
    const char *bad_content = "[general\ninvalid = = =\n";
    assert(fwrite(bad_content, 1, strlen(bad_content), f) == strlen(bad_content));
    fclose(f);

    bool reload_bad = woodland_config_reload(&server);
    assert(!reload_bad);
    /* 当前配置和策略严格保持不变 */
    assert(server.config->general.placement_policy == WOODLAND_PLACE_AUTOPLACE);
    assert(server.config->general.workspace_count == 7);
    assert(server.placement_policy == WOODLAND_PLACE_AUTOPLACE);

    /* 移除 placement_policy 恢复默认级联策略 */
    f = fopen(tmppath, "wb");
    assert(f != NULL);
    const char *no_placement = "[general]\nworkspace_count = 3\n";
    assert(fwrite(no_placement, 1, strlen(no_placement), f) == strlen(no_placement));
    fclose(f);

    bool reload_restore = woodland_config_reload(&server);
    assert(reload_restore);
    assert(server.config->general.placement_policy == WOODLAND_PLACE_CASCADE);
    assert(server.placement_policy == WOODLAND_PLACE_CASCADE);

    woodland_config_destroy(server.config);
    unlink(tmppath);
}

static void test_appearance_persist_roundtrip(void)
{
    /* 用临时 XDG_CONFIG_HOME 隔离，避免污染真实配置目录 */
    char tmpdir[] = "/tmp/woodland_appearance_XXXXXX";
    char *dir = mkdtemp(tmpdir);
    assert(dir != NULL);
    char config_home[512];
    snprintf(config_home, sizeof(config_home), "%s/config", dir);

    const char *old_home = getenv("XDG_CONFIG_HOME");
    setenv("XDG_CONFIG_HOME", config_home, 1);

    struct woodland_config *cfg = woodland_config_create_default();
    assert(cfg != NULL);

    /* 模拟 treeland-appearance 的 set_*：改 11 项里的代表字段 */
    free(cfg->cursor.theme);
    cfg->cursor.theme = strdup("Adwaita");
    cfg->cursor.size = 32;
    free(cfg->ssd.font);
    cfg->ssd.font = strdup("Noto Sans Bold 12");
    cfg->ssd.titlebar_height = 30;
    cfg->effects.corner_radius = 12;
    cfg->appearance.accent_set = true;
    cfg->appearance.accent_rgb = 0xFF0000;
    cfg->appearance.color_scheme_set = true;
    cfg->appearance.dark = true;
    free(cfg->appearance.icon_theme);
    cfg->appearance.icon_theme = strdup("Papirus");
    cfg->appearance.monospace_font = strdup("DejaVu Sans Mono");
    cfg->appearance.opacity_set = true;
    cfg->appearance.window_opacity = 0.5;
    cfg->appearance.antialias = false;
    cfg->appearance.hinting = 0;
    free(cfg->appearance.hintstyle);
    cfg->appearance.hintstyle = strdup("hintfull");
    free(cfg->appearance.rgba);
    cfg->appearance.rgba = strdup("vrgb");
    free(cfg->appearance.lcdfilter);
    cfg->appearance.lcdfilter = strdup("lcdnone");
    cfg->cursor.theme_core = false;

    assert(woodland_config_appearance_save(cfg));

    /* 用一个全新的默认 config 读回，验证恢复 */
    struct woodland_config *restored = woodland_config_create_default();
    assert(restored != NULL);
    woodland_config_appearance_overlay(restored);

    assert(strcmp(restored->cursor.theme, "Adwaita") == 0);
    assert(restored->cursor.size == 32);
    assert(strcmp(restored->ssd.font, "Noto Sans Bold 12") == 0);
    assert(restored->ssd.titlebar_height == 30);
    assert(restored->effects.corner_radius == 12);
    assert(restored->appearance.accent_set);
    assert(restored->appearance.accent_rgb == 0xFF0000);
    assert(restored->appearance.color_scheme_set);
    assert(restored->appearance.dark);
    assert(strcmp(restored->appearance.icon_theme, "Papirus") == 0);
    assert(strcmp(restored->appearance.monospace_font, "DejaVu Sans Mono") == 0);
    assert(restored->appearance.opacity_set);
    assert(restored->appearance.window_opacity == 0.5);
    assert(!restored->appearance.antialias);
    assert(restored->appearance.hinting == 0);
    assert(strcmp(restored->appearance.hintstyle, "hintfull") == 0);
    assert(strcmp(restored->appearance.rgba, "vrgb") == 0);
    assert(strcmp(restored->appearance.lcdfilter, "lcdnone") == 0);
    assert(!restored->cursor.theme_core);

    woodland_config_destroy(restored);
    woodland_config_destroy(cfg);

    /* 清理 */
    unlink(config_home); /* 不存在的文件忽略 */
    char wp[700];
    snprintf(wp, sizeof(wp), "%s/woodland/appearance.json", config_home);
    unlink(wp);
    snprintf(wp, sizeof(wp), "%s/woodland", config_home);
    rmdir(wp);
    rmdir(config_home);
    rmdir(dir);

    if (old_home) {
        setenv("XDG_CONFIG_HOME", old_home, 1);
    } else {
        unsetenv("XDG_CONFIG_HOME");
    }
}

/* appearance.json 的绝对路径写入位置：$XDG_CONFIG_HOME/woodland/appearance.json */
static void appearance_test_config_home(char *buf, size_t size, const char *tmpdir)
{
    snprintf(buf, size, "%s/config", tmpdir);
}

static void appearance_test_write_raw(const char *config_home, const char *content)
{
    char dir[700];
    snprintf(dir, sizeof(dir), "%s/woodland", config_home);
    /* mkdir -p（与 appearance_persist.c 一致） */
    char p[700];
    snprintf(p, sizeof(p), "%s", dir);
    for (char *c = p + 1; *c; c++) {
        if (*c == '/') {
            *c = '\0';
            mkdir(p, 0755);
            *c = '/';
        }
    }
    mkdir(p, 0755);
    char path[760];
    snprintf(path, sizeof(path), "%s/appearance.json", dir);
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    fputs(content, f);
    fclose(f);
}

static void appearance_test_cleanup(const char *tmpdir, const char *old_home)
{
    char config_home[512];
    appearance_test_config_home(config_home, sizeof(config_home), tmpdir);
    char wp[700];
    snprintf(wp, sizeof(wp), "%s/woodland/appearance.json", config_home);
    unlink(wp);
    snprintf(wp, sizeof(wp), "%s/woodland", config_home);
    rmdir(wp);
    rmdir(config_home);
    rmdir(tmpdir);
    if (old_home) {
        setenv("XDG_CONFIG_HOME", old_home, 1);
    } else {
        unsetenv("XDG_CONFIG_HOME");
    }
}

/* 未设过任何值的默认态 round-trip：标志位应保持 false，不被数值键误翻 */
static void test_appearance_persist_unset_roundtrip(void)
{
    char tmpdir[] = "/tmp/woodland_appearance_unset_XXXXXX";
    char *dir = mkdtemp(tmpdir);
    assert(dir != NULL);
    char config_home[512];
    appearance_test_config_home(config_home, sizeof(config_home), dir);
    const char *old_home = getenv("XDG_CONFIG_HOME");
    setenv("XDG_CONFIG_HOME", config_home, 1);

    /* 默认配置：什么都没设 */
    struct woodland_config *cfg = woodland_config_create_default();
    assert(cfg != NULL);
    assert(!cfg->appearance.accent_set);
    assert(!cfg->appearance.opacity_set);
    assert(!cfg->appearance.color_scheme_set);
    assert(cfg->appearance.icon_theme == NULL);
    assert(cfg->appearance.monospace_font == NULL);
    assert(woodland_config_appearance_save(cfg));

    struct woodland_config *restored = woodland_config_create_default();
    assert(restored != NULL);
    woodland_config_appearance_overlay(restored);

    /* 关键：数值键 0 / 0.000 不应翻转标志位 */
    assert(!restored->appearance.accent_set);
    assert(restored->appearance.accent_rgb == 0);
    assert(!restored->appearance.opacity_set);
    assert(restored->appearance.window_opacity == 0.0);
    assert(!restored->appearance.color_scheme_set);
    assert(!restored->appearance.dark);
    assert(restored->appearance.icon_theme == NULL);
    assert(restored->appearance.monospace_font == NULL);

    woodland_config_destroy(restored);
    woodland_config_destroy(cfg);
    appearance_test_cleanup(dir, old_home);
}

/* 空字符串 / null 回落、越界 clamp、malformed JSON 回退默认 */
static void test_appearance_persist_edge_cases(void)
{
    char tmpdir[] = "/tmp/woodland_appearance_edge_XXXXXX";
    char *dir = mkdtemp(tmpdir);
    assert(dir != NULL);
    char config_home[512];
    appearance_test_config_home(config_home, sizeof(config_home), dir);
    const char *old_home = getenv("XDG_CONFIG_HOME");
    setenv("XDG_CONFIG_HOME", config_home, 1);

    /* 1. 空字符串回落 + 越界 clamp + null 回落 */
    appearance_test_write_raw(config_home,
                              "{\"cursor_theme\":\"\",\"cursor_size\":999,"
                              "\"titlebar_height\":999,\"corner_radius\":9999,"
                              "\"icon_theme\":\"\",\"monospace_font\":null,"
                              "\"window_opacity\":2.5,\"opacity_set\":true,"
                              "\"accent_set\":true,\"accent_rgb\":16777215}");
    struct woodland_config *cfg = woodland_config_create_default();
    assert(cfg != NULL);
    woodland_config_appearance_overlay(cfg);

    /* 空串 cursor_theme 不应用（保持默认，协议层永不会写出空串） */
    assert(strcmp(cfg->cursor.theme, "default") == 0);
    assert(cfg->cursor.size == 256);                 /* clamp 到上限 */
    assert(cfg->ssd.titlebar_height == 200);          /* clamp 到上限 */
    assert(cfg->effects.corner_radius == WOODLAND_SSD_MAX_SIZE); /* clamp */
    assert(cfg->appearance.icon_theme == NULL);       /* 空串回落 NULL */
    assert(cfg->appearance.monospace_font == NULL);   /* null 回落 NULL */
    assert(cfg->appearance.opacity_set);
    assert(cfg->appearance.window_opacity == 1.0);    /* 2.5 clamp 到 1.0 */
    assert(cfg->appearance.accent_set);
    assert(cfg->appearance.accent_rgb == 0xFFFFFF);   /* 16777215 = 0xFFFFFF */
    woodland_config_destroy(cfg);

    /* 2. malformed JSON：回退当前值（全新默认） */
    appearance_test_write_raw(config_home, "{ this is not valid json");
    cfg = woodland_config_create_default();
    assert(cfg != NULL);
    woodland_config_appearance_overlay(cfg);
    /* 保持默认 */
    assert(cfg->cursor.size == 24);
    assert(cfg->ssd.titlebar_height == 32);
    assert(cfg->effects.corner_radius == 4);
    assert(!cfg->appearance.accent_set);
    assert(!cfg->appearance.opacity_set);
    woodland_config_destroy(cfg);

    /* 3. 空文件：不是损坏，静默用默认值（不报 malformed） */
    appearance_test_write_raw(config_home, "");
    cfg = woodland_config_create_default();
    assert(cfg != NULL);
    woodland_config_appearance_overlay(cfg);
    assert(cfg->cursor.size == 24);
    assert(cfg->ssd.titlebar_height == 32);
    assert(!cfg->appearance.accent_set);
    assert(!cfg->appearance.opacity_set);
    woodland_config_destroy(cfg);

    /* 4. 字体渲染字段：空串/null 保留默认值，hinting clamp 到 0/1 */
    appearance_test_write_raw(config_home,
                              "{\"antialias\":false,\"hinting\":5,"
                              "\"hintstyle\":\"\",\"rgba\":null,"
                              "\"lcdfilter\":\"\",\"cursor_theme_core\":false}");
    cfg = woodland_config_create_default();
    assert(cfg != NULL);
    woodland_config_appearance_overlay(cfg);
    assert(!cfg->appearance.antialias);
    assert(cfg->appearance.hinting == 1);
    assert(strcmp(cfg->appearance.hintstyle, "hintslight") == 0);
    assert(strcmp(cfg->appearance.rgba, "rgb") == 0);
    assert(strcmp(cfg->appearance.lcdfilter, "lcddefault") == 0);
    assert(!cfg->cursor.theme_core);
    woodland_config_destroy(cfg);

    /* 5. 超大 hinting 不触发 UB；含换行或结尾反斜杠的资源值被拒绝 */
    appearance_test_write_raw(config_home,
                              "{\"hintstyle\":\"hint\\nEvil\","
                              "\"rgba\":\"vrgb\\\\\","
                              "\"lcdfilter\":\"lcdnone\","
                              "\"hinting\":1e100}");
    cfg = woodland_config_create_default();
    assert(cfg != NULL);
    woodland_config_appearance_overlay(cfg);
    assert(cfg->appearance.hinting == 1);
    assert(strcmp(cfg->appearance.hintstyle, "hintslight") == 0);
    assert(strcmp(cfg->appearance.rgba, "rgb") == 0);
    assert(strcmp(cfg->appearance.lcdfilter, "lcdnone") == 0);
    woodland_config_destroy(cfg);

    appearance_test_write_raw(config_home, "{\"hinting\":0}");
    cfg = woodland_config_create_default();
    assert(cfg != NULL);
    woodland_config_appearance_overlay(cfg);
    assert(cfg->appearance.hinting == 0);
    woodland_config_destroy(cfg);

    appearance_test_cleanup(dir, old_home);
}

/*
 * toml 记录行号：规则解析要在"类型写错"这种语义错误里报行号，而语法错误之外
 * 解析器原来不留行号。注释、空行、多条 [[x]] 都不能让计数漂移。
 */
static void test_toml_line_numbers(void)
{
    const char *src =
        "# comment\n"               /* 1 */
        "\n"                        /* 2 */
        "top = 1\n"                 /* 3 */
        "[general]\n"              /* 4 */
        "a = 1\n"                   /* 5 */
        "# another\n"              /* 6 */
        "b = \"x\"\n"            /* 7 */
        "\n"                        /* 8 */
        "[[window_rule]]\n"        /* 9 */
        "name = \"first\"\n"      /* 10 */
        "effect_floating = true\n" /* 11 */
        "\n"                        /* 12 */
        "[[window_rule]]\n"        /* 13 */
        "name = \"second\"\n";    /* 14 */
    char err[128] = "";
    struct toml_doc *doc = toml_parse(src, err, sizeof(err));
    assert(doc != NULL);

    assert(doc->root->line == 0);
    struct toml_node *top = doc->root->nodes;
    assert(top && top->line == 3);

    const struct toml_table *gen = toml_find_table(doc, "general");
    assert(gen && gen->line == 4);
    assert(gen->nodes->line == 5);
    assert(gen->nodes->next->line == 7);

    const struct toml_table *r1 = toml_find_table(doc, "window_rule");
    assert(r1 && r1->line == 9);
    assert(r1->nodes->line == 10);
    assert(r1->nodes->next->line == 11);
    const struct toml_table *r2 = toml_next_table(r1, "window_rule");
    assert(r2 && r2->line == 13);
    assert(r2->nodes->line == 14);

    toml_free(doc);

    /* CRLF 与没有结尾换行：行号照常，不因为 '\r' 或缺少 '\n' 漂移 */
    doc = toml_parse("a = 1\r\n\r\n[t]\r\nb = 2", err, sizeof(err));
    assert(doc != NULL);
    assert(doc->root->nodes->line == 1);
    const struct toml_table *t = toml_find_table(doc, "t");
    assert(t && t->line == 3);
    assert(t->nodes->line == 4);
    toml_free(doc);
}

/* ==================== [[window_rule]] 解析 ==================== */

static struct woodland_config *parse_rules(const char *toml)
{
    struct woodland_config *c = woodland_config_parse_string(toml, strlen(toml), "t_rules");
    assert(c);
    return c;
}

static void test_window_rules_parse(void)
{
    struct woodland_config *c;

    /* 没有规则：空链表、空数组，不是错误 */
    c = parse_rules("[general]\nworkspace_count = 4\n");
    assert(wl_list_empty(&c->window_rules));
    assert(c->nwindow_rules == 0 && c->flat_rules == NULL);
    woodland_config_destroy(c);

    /* 字段映射：match 的 is/glob/语法糖、三态、枚举、一次性效果、字符串池 */
    c = parse_rules(
        "[[window_rule]]\n"
        "name = \"dde-panel\"\n"
        "priority = 100\n"
        "match_tag = \"org.deepin.treeland.snap-mask\"\n"
        "match_app_id = \"*nautilus*\"\n"
        "match_app_id_op = \"glob\"\n"
        "match_x11_role = \"PopupMenu\"\n"
        "match_title = \"Save*\"\n"
        "match_title_glob = true\n"
        "match_type = \"xwayland\"\n"
        "match_parent = \"forbidden\"\n"
        "match_floating = false\n"
        "match_workspace = \"2\"\n"
        "effect_floating = true\n"
        "effect_always_on_top = false\n"
        "effect_decoration = \"none\"\n"
        "effect_width = 1200\n"
        "effect_height = 800\n"
        "effect_center = true\n"
        "effect_workspace = \"3\"\n"
        "effect_output = \"DP-1\"\n");
    assert(c->nwindow_rules == 1 && c->flat_rules);
    const struct woodland_window_rule *r = &c->flat_rules[0];
    assert(strcmp(r->name, "dde-panel") == 0);
    assert(r->priority == 100 && r->enabled);
    assert(r->events == WOODLAND_RULE_ON_FIRST_MAP);
    assert(r->apply == WOODLAND_RULE_APPLY_INITIAL);
    /* 只写 value 不写 op：默认 is */
    assert(r->match.tag.op == WOODLAND_MATCH_IS);
    assert(strcmp(r->match.tag.value, "org.deepin.treeland.snap-mask") == 0);
    assert(r->match.app_id.op == WOODLAND_MATCH_GLOB);
    assert(r->match.title.op == WOODLAND_MATCH_GLOB); /* _glob = true 语法糖 */
    assert(r->match.x11_class.op == WOODLAND_MATCH_NONE);
    /* 只写 value 不写 op：x11_role 同样默认 is */
    assert(r->match.x11_role.op == WOODLAND_MATCH_IS);
    assert(strcmp(r->match.x11_role.value, "PopupMenu") == 0);
    assert(r->match.type == WOODLAND_RULE_TYPE_XWAYLAND);
    assert(r->match.parent == WOODLAND_RULE_PARENT_FORBIDDEN);
    /* 三态：写了 false 与没写必须不同 */
    assert(r->match.floating == WOODLAND_TRI_FALSE);
    assert(r->match.maximized == WOODLAND_TRI_UNSET);
    assert(strcmp(r->match.workspace_name, "2") == 0);
    assert(r->effects.floating == WOODLAND_TRI_TRUE);
    assert(r->effects.always_on_top == WOODLAND_TRI_FALSE);
    assert(r->effects.skip_taskbar == WOODLAND_TRI_UNSET);
    assert(r->effects.decoration == WOODLAND_RULE_DECO_NONE);
    assert(r->effects.geometry.width_set && r->effects.geometry.width == 1200);
    assert(r->effects.geometry.height_set && r->effects.geometry.height == 800);
    assert(!r->effects.geometry.x_set && !r->effects.geometry.y_set);
    assert(r->effects.center);
    assert(strcmp(r->effects.workspace_name, "3") == 0);
    assert(strcmp(r->effects.output_name, "DP-1") == 0);
    woodland_config_destroy(c);

    /* 规则顺序保持书写顺序；匿名规则 name 为 NULL；enabled = false 保留 */
    c = parse_rules(
        "[[window_rule]]\nname = \"a\"\nmatch_app_id = \"x\"\n"
        "[[window_rule]]\nmatch_app_id = \"y\"\nenabled = false\n");
    assert(c->nwindow_rules == 2);
    assert(strcmp(c->flat_rules[0].name, "a") == 0);
    assert(c->flat_rules[1].name == NULL && !c->flat_rules[1].enabled);
    woodland_config_destroy(c);

    /*
     * 类型写错：整条丢弃，其余规则照常。`effect_floating = "yes"` 如果被当 UNSET，
     * 规则会无声失效——这正是不用 toml_get_bool 的原因。
     */
    c = parse_rules(
        "[[window_rule]]\nname = \"bad-type\"\nmatch_app_id = \"x\"\neffect_floating = \"yes\"\n"
        "[[window_rule]]\nname = \"good\"\nmatch_app_id = \"y\"\neffect_floating = true\n");
    assert(c->nwindow_rules == 1);
    assert(strcmp(c->flat_rules[0].name, "good") == 0);
    woodland_config_destroy(c);

    /* 其他类型错误与不认识的枚举值：同样整条丢弃 */
    c = parse_rules("[[window_rule]]\nmatch_app_id = 5\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);
    c = parse_rules("[[window_rule]]\nmatch_app_id = \"x\"\npriority = \"high\"\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);
    c = parse_rules("[[window_rule]]\nmatch_app_id = \"x\"\neffect_decoration = \"fancy\"\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);
    c = parse_rules("[[window_rule]]\nmatch_app_id = \"x\"\nmatch_type = \"wayland\"\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);
    c = parse_rules("[[window_rule]]\nmatch_app_id = \"x\"\nevents = [\"on_close\"]\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);

    /* 语义校验走同一份 woodland_rule_set_validate：priority 越界、op 没 value、apply 未实现 */
    c = parse_rules("[[window_rule]]\nmatch_app_id = \"x\"\npriority = 5000\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);
    c = parse_rules("[[window_rule]]\nmatch_app_id_op = \"glob\"\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);
    c = parse_rules("[[window_rule]]\nmatch_app_id = \"x\"\napply = \"dynamic\"\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);
    /* 第三方 tag 合法（xdg-toplevel-tag 是通用协议） */
    c = parse_rules("[[window_rule]]\nmatch_tag = \"com.example.panel\"\neffect_floating = true\n");
    assert(c->nwindow_rules == 1);
    woodland_config_destroy(c);

    /* 未知键只提示不拒绝：拼错的键被忽略，规则本身仍然生效 */
    c = parse_rules("[[window_rule]]\nmatch_app_id = \"x\"\neffect_floatng = true\neffect_floating = true\n");
    assert(c->nwindow_rules == 1);
    assert(c->flat_rules[0].effects.floating == WOODLAND_TRI_TRUE);
    woodland_config_destroy(c);

    /* match_x11_role 的 _op / _glob 语法糖与其他 match_* 字段一致 */
    c = parse_rules(
        "[[window_rule]]\nmatch_x11_role = \"*Menu*\"\nmatch_x11_role_glob = true\n");
    assert(c->nwindow_rules == 1);
    assert(c->flat_rules[0].match.x11_role.op == WOODLAND_MATCH_GLOB);
    woodland_config_destroy(c);
    /* 不认识的枚举值（op 写错）：整条丢弃 */
    c = parse_rules(
        "[[window_rule]]\nmatch_x11_role = \"PopupMenu\"\nmatch_x11_role_op = \"regex\"\n");
    assert(c->nwindow_rules == 0);
    woodland_config_destroy(c);

    /* 摊平数组里的字符串指针指向池，规则集能直接求值 */
    c = parse_rules("[[window_rule]]\nmatch_app_id = \"org.example.App\"\neffect_floating = true\n");
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, c->flat_rules, c->nwindow_rules);
    struct woodland_rule_view_info info = {.app_id = "org.example.App"};
    struct woodland_view_policy pol;
    woodland_rule_evaluate(&set, &info, &pol);
    assert(pol.floating == WOODLAND_TRI_TRUE && pol.any_matched);
    info.app_id = "other";
    woodland_rule_evaluate(&set, &info, &pol);
    assert(pol.floating == WOODLAND_TRI_UNSET && !pol.any_matched);
    woodland_config_destroy(c);
}

static void test_window_rules_reload_restack(void)
{
    struct woodland_server server = {0};
    wl_list_init(&server.views);
    wl_list_init(&server.outputs);
    wl_list_init(&server.keyboards);
    wl_signal_init(&server.view_changed);
    server.config = woodland_config_create_default();
    assert(server.config != NULL);

    /* 1. 两个 always_on_top 窗口同时取消置顶，重载不得跳过其中任何一个 */
    struct woodland_view a = {
        .server = &server,
        .id = 1,
        .mapped = true,
        .deco_csd = true,
        .always_on_top = true,
        .app_id = "pin",
    };
    struct woodland_view b = {
        .server = &server,
        .id = 2,
        .mapped = true,
        .deco_csd = true,
        .always_on_top = true,
        .app_id = "pin",
    };
    wl_list_insert(server.views.prev, &a.link);
    wl_list_insert(server.views.prev, &b.link);

    struct woodland_config *cfg = parse_rules(
        "[[window_rule]]\n"
        "match_app_id = \"pin\"\n"
        "effect_always_on_top = false\n");
    woodland_config_apply(&server, cfg);
    assert(!a.always_on_top);
    assert(!b.always_on_top);

    wl_list_remove(&a.link);
    wl_list_remove(&b.link);

    /*
     * 2. 父子链重排：views 初始顺序 [parent(aot=true), other(aot=false), child(aot=false)]。
     *    先访问 parent 并取消置顶时，view_raise(parent) 会把 child 提前插到 other 之前；
     *    仅用 wl_list_for_each_safe 缓存单一 tmp（other）会漏掉被移走的 child，
     *    必须依赖快照遍历才能访问全部窗口。
     */
    struct woodland_view parent = {
        .server = &server,
        .id = 3,
        .mapped = true,
        .deco_csd = true,
        .always_on_top = true,
        .app_id = "parent",
    };
    struct woodland_view other = {
        .server = &server,
        .id = 4,
        .mapped = true,
        .deco_csd = true,
        .always_on_top = false,
        .app_id = "other",
    };
    struct woodland_view child = {
        .server = &server,
        .id = 5,
        .mapped = true,
        .deco_csd = true,
        .always_on_top = false,
        .parent = &parent,
        .app_id = "child",
    };
    wl_list_insert(server.views.prev, &parent.link);
    wl_list_insert(server.views.prev, &other.link);
    wl_list_insert(server.views.prev, &child.link);

    cfg = parse_rules(
        "[[window_rule]]\n"
        "match_app_id = \"parent\"\n"
        "effect_always_on_top = false\n"
        "[[window_rule]]\n"
        "match_app_id = \"child\"\n"
        "effect_always_on_top = true\n");
    woodland_config_apply(&server, cfg);
    assert(!parent.always_on_top);
    assert(child.always_on_top);

    wl_list_remove(&parent.link);
    wl_list_remove(&other.link);
    wl_list_remove(&child.link);
    woodland_rule_set_init(&server.rule_set, NULL, 0);
    woodland_config_destroy(server.config);
    server.config = NULL;
}

static void test_oversized_config_rejection(void)
{
    /* 1. woodland_config_parse_string 在 strndup 之前拒绝超限长度 */
    struct woodland_config *cfg =
        woodland_config_parse_string("workspace_count = 2\n",
                                     (size_t)TOML_MAX_INPUT_BYTES + 1, "oversized");
    assert(cfg != NULL);
    assert(cfg->general.workspace_count == 10);
    woodland_config_destroy(cfg);

    /* 2. woodland_config_load 与 reload 在分配/读取前拒绝超限文件 */
    char path[] = "/tmp/woodland_oversized_cfg_XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    const char *valid = "[general]\nworkspace_count = 3\n";
    assert(write(fd, valid, strlen(valid)) == (ssize_t)strlen(valid));
    close(fd);

    cfg = woodland_config_load(path);
    assert(cfg != NULL);
    assert(cfg->general.workspace_count == 3);

    struct woodland_server server = {0};
    wl_list_init(&server.views);
    wl_list_init(&server.outputs);
    wl_list_init(&server.workspaces);
    wl_list_init(&server.keyboards);
    wl_list_init(&server.touchpads);
    server.config = cfg;

    /* 扩展文件至 TOML_MAX_INPUT_BYTES + 1 */
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fseek(f, TOML_MAX_INPUT_BYTES, SEEK_SET) == 0);
    assert(fputc('\n', f) == '\n');
    fclose(f);

    /* reload 必须拒绝并保留原配置 */
    assert(!woodland_config_reload(&server));
    assert(server.config->general.workspace_count == 3);

    /* load 必须拒绝并回退默认值 */
    struct woodland_config *loaded = woodland_config_load(path);
    assert(loaded != NULL);
    assert(loaded->general.workspace_count == 10);
    woodland_config_destroy(loaded);

    woodland_config_destroy(server.config);
    server.config = NULL;
    unlink(path);
}

int main(void)
{
    test_default_config();
    test_parse_valid_toml();
    test_malformed_fallback();
    test_boundary_clamping();
    test_invalid_syntax_checks();
    test_json_dump();
    test_hot_reload_file();
    test_xwayland_config();
    test_touchpad_extended_config();
    test_animation_config();
    test_appearance_persist_roundtrip();
    test_appearance_persist_unset_roundtrip();
    test_appearance_persist_edge_cases();
    test_toml_line_numbers();
    test_window_rules_parse();
    test_window_rules_reload_restack();
    test_oversized_config_rejection();

    printf("test_config: all assertions passed\n");
    return 0;
}
