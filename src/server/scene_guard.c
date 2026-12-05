// SPDX-License-Identifier: GPL-2.0-only
/*
 * 必须最先定义：meson 全局带 -D_POSIX_C_SOURCE=200809L，会把 dladdr 与
 * Dl_info 从 <dlfcn.h> 里隐藏掉（glibc 只在 _GNU_SOURCE/_DEFAULT_SOURCE 下声明）。
 */
#define _GNU_SOURCE
#include "config.h"

#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>

#include "scene.h"
#include "scene_guard.h"

#if WOODLAND_HAVE_EFFECTS

/*
 * 只比较“模块基址”，不比较文件路径：静态链接的 scenefx 会落在可执行文件
 * 里，动态链接时则可能落在 libscenefx.so 里；两种布局都应该通过，唯一不能
 * 接受的是某个 helper 落到了另一个模块（典型是 libwlroots）。
 */
static const char *module_of(const void *fn, const void **base)
{
    Dl_info info;
    if (dladdr(fn, &info) == 0 || info.dli_fbase == NULL) {
        *base = NULL;
        return "<unknown>";
    }
    *base = info.dli_fbase;
    return info.dli_fname != NULL ? info.dli_fname : "<anonymous>";
}

const char *woodland_scene_guard_check(void)
{
    static char message[640];

    /*
     * wlr_scene_blur_create 是 scenefx 独有的符号，用它作为“权威模块”。
     * 不能用 wlr_scene_buffer_create 当基准：如果它本身被解析到 libwlroots，
     * 基准就跟着错了，守卫会静默通过。
     */
    const void *want = NULL;
    const char *want_name = module_of((const void *)&wlr_scene_blur_create, &want);

    /*
     * 只校验 woodland 自己直接调用、且结构体被 scenefx 加长的那些符号。
     *
     * 这里刻意不列 wlr_scene_surface_create / subsurface_tree_create /
     * xdg_surface_create / layer_surface_v1_create / drag_icon_create：
     * scenefx 0.5 并不导出它们（nm -D 里只有 buffer/tree/node/output 这一组），
     * 它们本来就链接自 libwlroots，双库混用是预期设计。它们的内部
     * wlr_scene_buffer_create 调用走 PLT，会解析到先进入全局作用域的 scenefx
     * 定义；只有发行版把 libwlroots 编成 -Bsymbolic-functions 时才会绑回自己，
     * 那种情况无法在运行期从函数地址反查（同一条惰性绑定没有对外可观测的
     * 句柄），只能靠打包时确认 wlroots 与 scenefx 用同一套 LDFLAGS 构建。
     */
    static const struct {
        const char *name;
        const void *fn;
    } helpers[] = {
        {"wlr_scene_create", (const void *)&wlr_scene_create},
        {"wlr_scene_tree_create", (const void *)&wlr_scene_tree_create},
        {"wlr_scene_buffer_create", (const void *)&wlr_scene_buffer_create},
        {"wlr_scene_buffer_from_node", (const void *)&wlr_scene_buffer_from_node},
        {"wlr_scene_node_destroy", (const void *)&wlr_scene_node_destroy},
        {"wlr_scene_node_at", (const void *)&wlr_scene_node_at},
    };

    if (want == NULL) {
        snprintf(message, sizeof(message),
                 "could not resolve the module backing scenefx's scene helpers; "
                 "scenefx symbol ownership is unverified");
        return message;
    }

    for (size_t i = 0; i < sizeof(helpers) / sizeof(helpers[0]); i++) {
        const void *got = NULL;
        const char *got_name = module_of(helpers[i].fn, &got);
        if (got == want) {
            continue;
        }
        snprintf(message, sizeof(message),
                 "%s resolves to %s instead of scenefx (%s). "
                 "wlr_scene_buffer is larger in scenefx; a libwlroots helper "
                 "would allocate the short struct and scenefx would read "
                 "corners/blur past its end. Rebuild so every scene helper "
                 "comes from scenefx, or check the linker's -Bsymbolic-functions.",
                 helpers[i].name, got_name, want_name);
        return message;
    }

    return NULL;
}

#else

const char *woodland_scene_guard_check(void)
{
    return NULL;
}

#endif
