// SPDX-License-Identifier: GPL-2.0-only
/*
 * effect 纯函数单测：圆角半径的取值优先级、四角怎么摊、blur region 怎么裁、
 * 运行期开关怎么压过一切。
 *
 * 不建 compositor、不碰 GPU——这些函数把"协议/配置里的意图"翻译成"要画多大
 * 半径、糊哪一块"。画不画由 [effects] 决定，所以这里既测配置生效的情况，
 * 也测 enabled=false 时"记录归记录、半径归 0"。
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <pixman.h>

#include "effect.h"
#include "scene.h"
#include "ssd.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"

static void clear_corners(struct woodland_effect_corners *c)
{
    memset(c, 0xA5, sizeof(*c)); /* 脏填充：函数漏写某个角会被断言抓到 */
}

int main(void)
{
    struct woodland_server server = {0};
    /* 堆上分配：woodland_config_destroy 连结构本身一起释放，栈上的不行 */
    struct woodland_config *config = woodland_config_create_default();
    assert(config != NULL);
    config->ssd.titlebar_height = WOODLAND_SSD_TITLEBAR_H;
    config->ssd.border_width = 1;
    server.config = config;

    struct woodland_view view = {0};
    view.server = &server;

    /* ---- 1) 半径来源：默认 4（与菜单一致），配置生效 ---- */
    assert(config->effects.corner_radius == 4);
    assert(woodland_effect_corner_radius(&view) == 4);
    config->effects.corner_radius = 12;
    assert(woodland_effect_corner_radius(&view) == 12);

    /* 空视图 / 无配置也不能崩，按 0 处理 */
    assert(woodland_effect_corner_radius(NULL) == 0);
    struct woodland_view orphan = {0};
    assert(woodland_effect_corner_radius(&orphan) == 0);

    /* ---- 2) 客户端覆盖 > 配置 ---- */
    view.ssd_overrides.corner_radius_set = true;
    view.ssd_overrides.corner_radius = 4;
    assert(woodland_effect_corner_radius(&view) == 4);

    /* 覆盖值也要 clamp：上界按 SSD 几何上界收，负数归 0 */
    view.ssd_overrides.corner_radius = WOODLAND_SSD_MAX_SIZE + 500;
    assert(woodland_effect_corner_radius(&view) == WOODLAND_SSD_MAX_SIZE);
    view.ssd_overrides.corner_radius = -7;
    assert(woodland_effect_corner_radius(&view) == 0);

    /* 配置值同样 clamp（配置解析里也拦一次，这里守的是函数自己的契约） */
    view.ssd_overrides.corner_radius_set = false;
    config->effects.corner_radius = 5000;
    assert(woodland_effect_corner_radius(&view) == WOODLAND_SSD_MAX_SIZE);
    config->effects.corner_radius = -1;
    assert(woodland_effect_corner_radius(&view) == 0);

    /* ---- 3) 四角：有标题栏只圆下角，上角归 SSD ---- */
    config->effects.corner_radius = 10;
    struct woodland_effect_corners c;
    clear_corners(&c);
    woodland_effect_corners(&view, &c);
    assert(c.top_left == 0 && c.top_right == 0);
    assert(c.bottom_left == 10 && c.bottom_right == 10);

    /* ---- 4) 无标题栏（协议 hide 或配置高度为 0）：四角都圆 ---- */
    view.ssd_overrides.titlebar_hidden = true;
    clear_corners(&c);
    woodland_effect_corners(&view, &c);
    assert(c.top_left == 10 && c.top_right == 10);
    assert(c.bottom_left == 10 && c.bottom_right == 10);

    view.ssd_overrides.titlebar_hidden = false;
    config->ssd.titlebar_height = 0;
    clear_corners(&c);
    woodland_effect_corners(&view, &c);
    assert(c.top_left == 10 && c.bottom_right == 10);
    config->ssd.titlebar_height = WOODLAND_SSD_TITLEBAR_H;

    /* CSD 视图或全局禁用 SSD：没有服务端标题栏，四角都圆 */
    view.deco_csd = true;
    clear_corners(&c);
    woodland_effect_corners(&view, &c);
    assert(c.top_left == 10 && c.top_right == 10);
    assert(c.bottom_left == 10 && c.bottom_right == 10);
    view.deco_csd = false;

    config->ssd.enabled = false;
    clear_corners(&c);
    woodland_effect_corners(&view, &c);
    assert(c.top_left == 10 && c.top_right == 10);
    assert(c.bottom_left == 10 && c.bottom_right == 10);
    config->ssd.enabled = true;

    /* ---- 5) 最大化 / 全屏：一律直角（圆角会在屏幕边缘漏出后面） ---- */
    view.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    clear_corners(&c);
    woodland_effect_corners(&view, &c);
    assert(c.top_left == 0 && c.top_right == 0 && c.bottom_left == 0 && c.bottom_right == 0);
    view.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;

    view.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;
    clear_corners(&c);
    woodland_effect_corners(&view, &c);
    assert(c.top_left == 0 && c.bottom_left == 0);
    view.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;

    /* ---- 5.1) 贴边半屏/四分之一屏：与最大化一样全部归零 ---- */
    static const uint32_t snap_edge_cases[] = {
        WLR_EDGE_LEFT,
        WLR_EDGE_RIGHT,
        WLR_EDGE_TOP,
        WLR_EDGE_BOTTOM,
        WLR_EDGE_LEFT | WLR_EDGE_TOP,
        WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM,
    };
    for (size_t i = 0; i < sizeof(snap_edge_cases) / sizeof(snap_edge_cases[0]); i++) {
        view.snapped_edges = snap_edge_cases[i];
        clear_corners(&c);
        woodland_effect_frame_corners(&view, &c);
        assert(c.top_left == 0 && c.top_right == 0 && c.bottom_left == 0 && c.bottom_right == 0);

        clear_corners(&c);
        woodland_effect_corners(&view, &c);
        assert(c.top_left == 0 && c.top_right == 0 && c.bottom_left == 0 && c.bottom_right == 0);
    }
    view.snapped_edges = 0;
    /* ---- 6) blur region：空区域 / 非法尺寸不成立 ---- */
    struct wlr_box box = {0};
    pixman_region32_t region;
    pixman_region32_init(&region);
    assert(!woodland_effect_blur_box(&region, 400, 300, &box));
    assert(!woodland_effect_blur_box(NULL, 400, 300, &box));
    pixman_region32_init_rect(&region, 0, 0, 10, 10);
    assert(!woodland_effect_blur_box(&region, 0, 300, &box));
    assert(!woodland_effect_blur_box(&region, 400, 0, &box));

    /* ---- 7) 正常区域原样取包围盒 ---- */
    pixman_region32_clear(&region);
    pixman_region32_init_rect(&region, 50, 40, 200, 100);
    assert(woodland_effect_blur_box(&region, 400, 300, &box));
    assert(box.x == 50 && box.y == 40 && box.width == 200 && box.height == 100);

    /* ---- 8) 越界：裁到 surface 尺寸 ---- */
    pixman_region32_clear(&region);
    pixman_region32_init_rect(&region, 350, 250, 200, 200);
    assert(woodland_effect_blur_box(&region, 400, 300, &box));
    assert(box.x == 350 && box.y == 250 && box.width == 50 && box.height == 50);

    /* 完全落在 surface 外：不成立，不是"裁成 0 宽" */
    pixman_region32_clear(&region);
    pixman_region32_init_rect(&region, 500, 400, 50, 50);
    assert(!woodland_effect_blur_box(&region, 400, 300, &box));

    /* 负坐标一侧同样裁 */
    pixman_region32_clear(&region);
    pixman_region32_init_rect(&region, -20, -20, 100, 100);
    assert(woodland_effect_blur_box(&region, 400, 300, &box));
    assert(box.x == 0 && box.y == 0 && box.width == 80 && box.height == 80);

    /* ---- 9) 提交状态：设区域 → blur=true，空区域 → 撤掉 ---- */
    pixman_region32_clear(&region);
    pixman_region32_init_rect(&region, 10, 20, 100, 50);
    assert(!woodland_effect_blur_visible(&view));
    woodland_effect_set_blur_region(&view, &region, 400, 300);
    assert(woodland_effect_blur_visible(&view));
    assert(view.effect.blur_region.x == 10 && view.effect.blur_region.width == 100);

    /* 空区域 = 客户端撤掉模糊 */
    pixman_region32_clear(&region);
    woodland_effect_set_blur_region(&view, &region, 400, 300);
    assert(!woodland_effect_blur_visible(&view));
    assert(view.effect.blur_region.width == 0 && view.effect.blur_region.height == 0);

    /* region 传 NULL 等价于空（协议里 set_blur_region(NULL) 的语义） */
    woodland_effect_set_blur_region(&view, NULL, 400, 300);
    assert(!woodland_effect_blur_visible(&view));

    /* ---- 10) 逐 buffer 圆角：只有贴窗口边的角才圆 ---- */
    struct woodland_effect_corners window = {12, 12, 12, 12};
    struct woodland_effect_corners per;

    /* 主 buffer：占满 400x300，四角全跟着圆 */
    clear_corners(&per);
    woodland_effect_buffer_corners(&window, 0, 0, 400, 300, 400, 300, &per);
    assert(per.top_left == 12 && per.top_right == 12);
    assert(per.bottom_left == 12 && per.bottom_right == 12);

    /* 中间的 subsurface（视频、输入法候选框）：哪个角都不贴边 */
    clear_corners(&per);
    woodland_effect_buffer_corners(&window, 50, 60, 100, 80, 400, 300, &per);
    assert(per.top_left == 0 && per.top_right == 0);
    assert(per.bottom_left == 0 && per.bottom_right == 0);

    /* 左上角的 child：只圆左上 */
    clear_corners(&per);
    woodland_effect_buffer_corners(&window, 0, 0, 100, 80, 400, 300, &per);
    assert(per.top_left == 12 && per.top_right == 0);
    assert(per.bottom_left == 0 && per.bottom_right == 0);

    /* 右下角的一块：只圆右下——这正是"父 buffer 圆了、subsurface 又盖成直角"的修法 */
    clear_corners(&per);
    woodland_effect_buffer_corners(&window, 300, 220, 100, 80, 400, 300, &per);
    assert(per.top_left == 0 && per.top_right == 0);
    assert(per.bottom_left == 0 && per.bottom_right == 12);

    /* 整条右边（比如侧边栏 subsurface）：右上 + 右下 */
    clear_corners(&per);
    woodland_effect_buffer_corners(&window, 300, 0, 100, 300, 400, 300, &per);
    assert(per.top_left == 0 && per.top_right == 12);
    assert(per.bottom_left == 0 && per.bottom_right == 12);

    /* 越界（subsurface 比父 surface 大）：按贴边算，仍要圆 */
    clear_corners(&per);
    woodland_effect_buffer_corners(&window, -10, -10, 420, 320, 400, 300, &per);
    assert(per.top_left == 12 && per.bottom_right == 12);

    /* 上角本来是 0（有标题栏的内容）：逐 buffer 之后依然是 0，别把 0 变成半径 */
    struct woodland_effect_corners under_titlebar = {0, 0, 12, 12};
    clear_corners(&per);
    woodland_effect_buffer_corners(&under_titlebar, 0, 0, 400, 300, 400, 300, &per);
    assert(per.top_left == 0 && per.top_right == 0);
    assert(per.bottom_left == 12 && per.bottom_right == 12);

    /* 非法输入：不写脏值，四角归 0 */
    clear_corners(&per);
    woodland_effect_buffer_corners(&window, 0, 0, 0, 0, 400, 300, &per);
    assert(per.top_left == 0 && per.bottom_right == 0);
    clear_corners(&per);
    woodland_effect_buffer_corners(NULL, 0, 0, 400, 300, 400, 300, &per);
    assert(per.top_left == 0 && per.bottom_right == 0);
    woodland_effect_buffer_corners(&window, 0, 0, 400, 300, 400, 300, NULL);

    /* ---- 11) 运行期开关：enabled 压过客户端覆盖与配置半径 ---- */
    assert(woodland_effect_server_enabled(&server)); /* 默认开 */
    assert(woodland_effect_server_blur_enabled(&server));

    config->effects.enabled = false;
    view.ssd_overrides.corner_radius_set = true;
    view.ssd_overrides.corner_radius = 8;
    config->effects.corner_radius = 16;
    assert(woodland_effect_corner_radius(&view) == 0);
    clear_corners(&c);
    woodland_effect_corners(&view, &c);
    assert(c.top_left == 0 && c.bottom_right == 0);

    /* 总开关关掉时，blur 写 true 也不该生效 */
    config->effects.blur = true;
    assert(!woodland_effect_server_enabled(&server));
    assert(!woodland_effect_server_blur_enabled(&server));

    /* 总开关开着、只关模糊：圆角还在，模糊停 */
    config->effects.enabled = true;
    config->effects.blur = false;
    assert(woodland_effect_server_enabled(&server));
    assert(!woodland_effect_server_blur_enabled(&server));
    assert(woodland_effect_corner_radius(&view) == 8); /* 覆盖值重新生效 */

    /* 空 server / 空配置：一律当作关掉，不崩 */
    assert(!woodland_effect_server_enabled(NULL));
    struct woodland_server bare = {0};
    assert(!woodland_effect_server_enabled(&bare));
    assert(!woodland_effect_server_blur_enabled(&bare));

    /* ---- 12) 窗口阴影参数换算 ---- */
    struct woodland_effect_shadow sp;
    /* 默认配置未开启阴影 */
    assert(!woodland_effect_shadow_params(&view, &sp));
    assert(!woodland_effect_shadow_params(NULL, &sp));

    /* 客户端覆盖：配置没开也按客户端参数生成 */
    view.ssd_overrides.shadow_set = true;
    view.ssd_overrides.shadow_radius = 20;
    view.ssd_overrides.shadow_dx = 0;
    view.ssd_overrides.shadow_dy = 6;
    view.ssd_overrides.shadow_rgba = 0x11223380;
    assert(woodland_effect_shadow_params(&view, &sp));
    assert(sp.radius == 20);
    assert(sp.offset_x == 0 && sp.offset_y == 6);
    assert((int)(sp.color[3] * 255.0f + 0.5f) == 0x80);

    /* 最大化/全屏/贴边不应有阴影 */
    view.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    assert(!woodland_effect_shadow_params(&view, &sp));
    view.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;
    assert(!woodland_effect_shadow_params(&view, &sp));
    view.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    view.snapped_edges = WLR_EDGE_LEFT;
    assert(!woodland_effect_shadow_params(&view, &sp));
    view.snapped_edges = WLR_EDGE_RIGHT;
    assert(!woodland_effect_shadow_params(&view, &sp));
    view.snapped_edges = WLR_EDGE_LEFT | WLR_EDGE_TOP;
    assert(!woodland_effect_shadow_params(&view, &sp));
    view.snapped_edges = 0;

    /* 配置启用全局阴影：激活态正常透明度，非激活态淡化 */
    view.ssd_overrides.shadow_set = false;
    config->effects.shadow = true;
    config->effects.shadow_radius = 15;
    config->effects.shadow_offset_x = 2;
    config->effects.shadow_offset_y = 5;
    config->effects.shadow_color = 0xAA102030;
    view.activated = true;
    assert(woodland_effect_shadow_params(&view, &sp));
    assert(sp.radius == 15 && sp.offset_x == 2 && sp.offset_y == 5);

    /* 全局配置阴影下，贴边各方向同样不应有阴影 */
    view.snapped_edges = WLR_EDGE_LEFT;
    assert(!woodland_effect_shadow_params(&view, &sp));
    view.snapped_edges = WLR_EDGE_BOTTOM;
    assert(!woodland_effect_shadow_params(&view, &sp));
    view.snapped_edges = 0;
    float active_alpha = sp.color[3];
    view.activated = false;
    assert(woodland_effect_shadow_params(&view, &sp));
    assert(sp.color[3] < active_alpha);

    /* ---- 13) CSD 视图忽略 treeland-decoration 圆角/阴影覆盖 ---- */
    config->effects.shadow = false;
    config->effects.corner_radius = 10;
    view.deco_csd = true;
    view.ssd_overrides.corner_radius_set = true;
    view.ssd_overrides.corner_radius = 20;
    assert(woodland_effect_corner_radius(&view) == 10);
    view.ssd_overrides.shadow_set = true;
    view.ssd_overrides.shadow_radius = 20;
    view.ssd_overrides.shadow_rgba = 0x11223380;
    assert(!woodland_effect_shadow_params(&view, &sp));
    view.ssd_overrides.corner_radius_set = false;
    view.ssd_overrides.shadow_set = false;
    view.deco_csd = false;

    pixman_region32_fini(&region);
    woodland_config_destroy(config);

    printf("test_effect: ok\n");
    return 0;
}
