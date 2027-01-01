// SPDX-License-Identifier: GPL-2.0-only
/*
 * 调试接口的命令层：一条命令 -> 一段 JSON。
 *
 * 这一层不认识 socket，也不认识事件循环：输入是一个字符串，输出是一个
 * woodland_json 缓冲。好处是它可以在单元测试里直接调，不用起监听、
 * 不用连客户端；换传输方式（比如以后加个 fifo）也不用改这里。
 *
 * 这里的命令全部只读。写命令（移动/聚焦/注入输入）在 ctl.c，且只有
 * --debug-ctl 打开时才生效：默认调试 socket 仍然是只读的。
 */
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include "scene.h"
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_security_context_v1.h>
#include <wlr/util/box.h>
#include <wlr/util/edges.h>

#include "config.h"
#include "effect.h"
#include "focus.h"
#include "ipc.h"
#include "ipc_internal.h"
#include "layout.h"
#include "layer.h"
#include "magnifier.h"
#include "output.h"
#include "placement.h"
#include "protocol_action.h"
#include "protocol_appearance.h"
#include "protocol_dde_shell.h"
#include "protocol_remote_subsurface.h"
#include "protocol_security_context.h"
#include "protocol_toplevel.h"
#include "protocol_wine.h"
#include "protocol_xwindow.h"
#include "selfcheck.h"
#include "show_desktop.h"
#include "ssd.h"
#include "trace.h"
#include "util/json.h"
#include "util/listener.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"
#include "output_config.h"
#include "multitask_view.h"
#include "window_menu.h"
#include "window_switcher.h"
#include "workspace.h"

/* 场景树转储的递归深度与节点上限：防止一次 dump 输出几百 KB */
/* 窗口多了一层 root_tree（几何动画渲染偏移，见 docs/animation.md §4.2），6 层会截掉 SSD 描边 */
#define SCENE_MAX_DEPTH 8
#define SCENE_MAX_NODES 2000

/* ==================== 命令文档：help 的唯一事实源 ==================== */

/*
 * help 的自描述表。加新命令时在这里补一份字段清单，help 的输出就自动
 * 跟上——调用方（脚本或 AI）不需要读 commands.c 就知道能问什么、
 * 每个字段是什么类型。desc 用英文短句：它会被 grep/jq 消费。
 */
struct ipc_field_doc {
    const char *name;
    const char *type;
    const char *desc;
};

/*
 * 命令表同时承担三件事：匹配命令名（含别名）、生成 help、决定调用哪个
 * handler。三处不再各维护一份，新增命令只改这张表。
 */
struct ipc_command {
    const char *const *names;   /* 第一个是规范名，其余为别名，NULL 结尾 */
    const char *desc;
    const struct ipc_field_doc *fields;
    size_t nfields;
    bool (*handler)(struct woodland_server *server, const char *args,
                    struct woodland_json *out);
};

/* 字段数从数组大小算，不手数——手数迟早数错 */
#define IPC_FIELDS_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))

static const struct ipc_field_doc ping_fields[] = {
    {"pid", "int", "compositor process id"},
    {"renderer_recoveries", "int", "completed GPU reset renderer recoveries"},
};

static const struct ipc_field_doc magnifier_fields[] = {
    {"active", "bool", "magnifier engaged (zoom > 1.0 or animating toward it)"},
    {"zoom", "double", "current zoom factor (1.0..16.0)"},
    {"target", "double", "zoom the tween is heading to"},
    {"step", "int", "[a11y] magnifier_step in percent"},
    {"animate", "bool", "[a11y] magnifier_animate"},
};

static const struct ipc_field_doc get_tree_fields[] = {
    {"views[].anim_offset", "[int,int]", "geometry tween render offset, [0,0] at rest"},
    {"schema_version", "int", "wctl JSON schema version (incremented on breaking changes)"},
    {"pid", "int", "compositor process id"},
    {"ipc", "str", "debug socket path"},
    {"placement_policy", "str", "cascade | center | cursor | autoplace"},
    {"self_check", "bool", "--self-check was given at startup"},
    {"effects", "bool", "[effects] enabled: runtime effects master switch"},
    {"effects_blur", "bool", "[effects] enabled && blur: runtime blur capability"},
    {"outputs", "obj[]",
     "name, uuid (str|null), enabled, box[x,y,w,h], workarea, width, "
     "height, scale (per-mille), tearing_allowed"},
    {"workspace", "obj", "current: str, current_id: str, all: str[], all_ids: str[]"},
    {"compositor_action", "obj",
     "treeland-compositor-action: available (bool), trigger_count (int), "
     "last_action (int, 0 before any trigger), "
     "last_outcome (str|null: none|switched|no_workspace|multitask|show_desktop|no_view|unsupported|invalid)"},
    {"shortcut_manager", "obj",
     "treeland-shortcut-manager-v3: available (bool), acquired (bool), "
     "manager_count (int), binding_count (int), capture_count (int), "
     "capture_pending (bool), activation_count (int), last_action (int), "
     "last_outcome (str|null), last_activation (str|null), bindings (obj[]: "
     "name, kind: key|swipe|hold, key, flags, finger, direction, action)"},
    {"appearance", "obj",
     "treeland-appearance: available (bool), observer_count, manager_count, "
     "cursor_theme (str), cursor_width/height (int), font (str), font_family, "
     "font_size_pt10, monospace_font (str|null), icon_theme (str), accent "
     "(int[3]), accent_set (bool), window_opacity_milli (int), "
     "window_opacity_set (bool), color_scheme (str: light|dark), "
     "color_scheme_set (bool), titlebar_height (int), corner_radius (int), "
     "recorded_only (str[]: settings that are stored but not rendered), "
     "request_count, applied_count, recorded_count, invalid_count, "
     "last_request (str|null), last_outcome (str: none|applied|clamped|"
     "recorded|invalid)"},
    {"toplevel_manager", "obj",
     "treeland-foreign-toplevel-manager-v3: available (bool), bindings (int), "
     "toplevels (int: mapped windows tracked), contexts (int: dock preview "
     "contexts), request_count (int), last_request (str|null), "
     "last_outcome (str|null), dock_request_count (int), "
     "last_dock_request (str|null), dock_preview (str: rendered|idle), "
     "dock_preview_rows (int), dock_preview_owner (bool), "
     "dock_preview_pointer_inside (bool), "
     "dock_preview_x/y/width/height (int: popover rect, x/y -1 when hidden)"},
    {"security_context", "obj",
     "wp-security-context-v1: available (bool), commit_count (int), "
     "last_engine (str|null), last_app_id (str|null), "
     "last_instance_id (str|null)"},
    {"xwindow_control", "obj",
     "treeland-xwindow-control-v1: available (bool: global advertised), "
     "bindings (int), xwayland (bool: move hook wired), request_count, "
     "success_count, failure_count (int), last_wid (int), "
     "last_dx/last_dy (int: rounded px), "
     "last_dx_fixed/last_dy_fixed (int: raw 24.8 fixed, /256 for px), "
     "last_outcome (str: none|moved|no_xwayland|invalid_anchor|no_window|"
     "out_of_range|callback_failed), last_anchor (int[2]|null), "
     "last_target (int[2]|null), "
     "last_target_kind (str|null: managed|unmanaged), last_view_id (int)"},
    {"remote_subsurface", "obj",
     "treeland-remote-subsurface-v1: available (bool), bindings, "
     "active_exports, active_subsurfaces, export_count, create_count, "
     "reject_count, invalid_sibling_count, restack_count, position_count, "
     "subsurfaces (obj[]: place, x, y, mapped, scene_attached)"},
    {"focus", "obj", "same fields as get_focus"},
    {"snap_preview", "obj",
     "snap preview overlay: active, edges[], box[x,y,w,h], output"},
    {"dnd", "obj",
     "wl_data_device drag: active (bool), dropped (bool), "
     "icon{w,h,visible}, target (str|null: app_id, else title, else layer "
     "namespace — the surface under the cursor)"},
    {"window_menu", "obj",
     "window menu: active (bool), view (int), x, y"},
    {"multitask_view", "obj",
     "multitask overview: active (bool), workspace (str|null), "
     "card_count (int), thumb_count (int), dropped_cards (int), "
     "dropped_workspaces (int), selected_index (int), selected_view (int|null)"},
    {"window_switcher", "obj",
     "Alt+Tab switcher: active (bool), count (int: candidates in the "
     "snapshot), index (int: highlighted position, -1 = none), "
     "selected (int: view id under the highlight, 0 = none)"},
    {"show_desktop", "obj",
     "show-desktop state: available (bool), active (bool), "
     "hidden_count (int: windows this feature hid), "
     "restore_focus (int: view id that had focus before hiding, 0 = none)"},
    {"views", "obj[]",
     "per view: id, kind, z, title, app_id, tag, "
     "tag_kind (str|null: privileged_overlay|snap_mask|im_candidate_panel), "
     "special_layer (str|null: privileged_overlay_tree|snap_mask_tree|popup_tree), "
     "workspace, workspace_id, "
     "output, lifecycle, mapped, placed, mode, minimized, maximized, "
     "fullscreen, override_redirect, csd, focused, "
     "activated, focusable, restorable, scene_visible, tearing, parent, "
     "policy_floating/policy_maximized/policy_fullscreen/policy_minimized/"
     "policy_always_on_top/policy_skip_taskbar (str: true|false|unset), "
     "policy_decoration (str|null: server|client|none), "
     "rules_matched (bool), rules_matched_count (int), "
     "foreign_toplevel{tracked,identifier,handles,icon_geometry}, "
     "outer[x,y,w,h], content[x,y,w,h], "
     "ssd{present,active,margins,"
     "palette{dark,titlebar_active,titlebar_inactive,"
     "border_active,border_inactive}}, "
     "icon{client_name,client_buffers,source}, "
     "deco{managed,titlebar,border_width,border_rgba,"
     "corner_radius,shadow_radius,shadow_offset,"
     "shadow_rgba,rendered[]}, "
     "bg_effect{blur,region[x,y,w,h]}, limits, snapped[], scale_filter, "
     "security_context{sandboxed,sandbox_engine,app_id,instance_id}"},
    {"count", "int", "number of views"},
    {"layer_surfaces", "obj[]",
     "per layer-shell surface: namespace, output, layer (0=background..3=overlay), "
     "scope (str|null: desktop|launchpad|quick-launchpad — in-layer z special case), "
     "mapped"},
};

static const struct ipc_field_doc get_focus_fields_doc[] = {
    {"view", "int|null", "focused view id (recorded focus)"},
    {"recorded_view", "int|null", "id the compositor tracks as focused"},
    {"keyboard_view", "int|null", "view holding real keyboard focus"},
    {"keyboard_focused", "bool", "some surface has keyboard focus"},
    {"pointer_view", "int|null", "view holding real pointer focus"},
    {"layer", "str|null", "namespace of focused layer-shell surface"},
    {"seat", "bool", "a seat exists"},
    {"title", "str|null", "title of the focused view"},
};

static const struct ipc_field_doc get_trace_fields[] = {
    {"enabled", "bool", "false unless started with --trace"},
    {"capacity", "int", "ring size"},
    {"count", "int", "entries still in the ring"},
    {"total", "int", "entries ever written"},
    {"dropped", "int", "total - count: overwritten before you asked"},
    {"entries", "obj[]",
     "seq, ms, obj, what, detail — what/why of each "
     "state-change decision, oldest first"},
};

static const struct ipc_field_doc get_listeners_fields[] = {
    {"count", "int", "listeners registered right now"},
    {"overflow", "int",
     "non-zero means registrations the table could not "
     "record: a leak, not a dump problem"},
    {"listeners", "obj[]",
     "seq (registration order — listeners fire in "
     "this order), name, emits"},
};

static const struct ipc_field_doc dump_scene_fields[] = {
    {"tree", "obj",
     "scene graph: type, enabled, x, y, w, h, "
     "rgba|opacity+has_buffer+corners, rect corners+clip, children[], truncated"},
    {"nodes", "int", "nodes emitted (caps at 2000, depth 8)"},
    {"error", "str", "set instead of tree when no scene exists"},
};

static const struct ipc_field_doc self_check_fields[] = {
    {"ok", "bool", "true when every invariant held"},
    {"failures", "int", "number of failed checks"},
    {"checks", "obj[]", "name, ok, and expected/actual on failure"},
};

static const struct ipc_field_doc get_config_fields[] = {
    {"config", "obj", "full runtime configuration tree"},
};

static const struct ipc_field_doc reload_config_fields[] = {
    {"reloaded", "bool", "true if reloaded from config file"},
    {"path", "str|null", "path of loaded configuration file"},
};

static const struct ipc_field_doc get_shortcuts_fields[] = {
    {"shortcut_manager", "obj",
     "same subtree as get_tree.shortcut_manager: available, acquired, "
     "manager_count, binding_count, capture_count, capture_pending, "
     "activation_count, last_action, last_outcome, last_activation, "
     "bindings (obj[]: name, kind: key|swipe|hold, key, flags, finger, "
     "direction, action)"},
};

static const struct ipc_field_doc get_config_files_fields[] = {
    {"config_toml", "obj",
     "resolved_path (str: search result, null when no file found), "
     "loaded_path (str|null: what the running config came from), exists "
     "(bool: resolved_path readable)"},
    {"appearance_json", "obj", "path (str), exists (bool: readable on disk)"},
    {"outputs_json", "obj", "path (str), exists (bool)"},
    {"output_uuids_json", "obj", "path (str), exists (bool)"},
    {"shortcut_client", "obj",
     "WOODLAND_SHORTCUTD env override (str|null; off/empty means disabled)"},
};

static const struct ipc_field_doc config_schema_fields[] = {
    {"schema", "obj", "JSON Schema (draft-07) of config.toml; kept in sync with src/config/config.c by hand"},
};

static const struct ipc_field_doc pixel_fields[] = {
    {"x", "int", "layout x coordinate"},
    {"y", "int", "layout y coordinate"},
    {"output", "str", "output name covering (x,y)"},
    {"buffer_coords", "int[2]", "buffer-space [bx, by] coordinates"},
    {"rgba", "int[4]", "sampled RGBA bytes [0..255]"},
    {"hex", "str", "sampled color as #rrggbb"},
    {"source", "obj",
     "kind, node_type, view/title/app_id/activated/namespace, "
     "expected_hex, expected_source, matches_expected, channel_delta"},
};

static const struct ipc_field_doc screenshot_fields[] = {
    {"output", "str", "output name"},
    {"dumped_ppm", "str", "optional path written by --dump-ppm (requires --debug-ctl)"},
    {"region", "int[4]", "sampled logical layout box [x,y,w,h]"},
    {"buffer_box", "int[4]", "sampled buffer box [bx,by,bw,bh]"},
    {"total_pixels", "int", "pixels sampled"},
    {"unique_colors", "int", "distinct RGBA colors in region"},
    {"dominant", "obj[]", "top 8 colors: hex, rgba[4], count"},
    {"center", "obj", "region center {x, y, hex, rgba[4], source}"},
    {"match", "obj",
     "optional expected-color stats: expected_hex, expected_source, "
     "tolerance, count, ratio_milli"},
};

static const struct ipc_field_doc wait_fields[] = {
    {"condition", "str",
     "view_mapped|view_unmapped|view_count|focus|workspace|multitask|"
     "window_menu|window_switcher|snap_preview|output_count|pixel|trace"},
    {"matched", "bool", "true when condition held before timeout"},
    {"elapsed_ms", "int", "time waited in ms"},
    {"timeout_ms", "int", "timeout limit in ms (present on timeout)"},
};

static const struct ipc_field_doc help_fields[] = {
    {"schema_version", "int", "wctl JSON schema version (incremented on breaking changes)"},
    {"commands", "obj[]", "this list: name, desc, fields[{name,type,desc}]"},
};
/* handler 原型：表在上面，实现在后面；新增命令时两边一起补 */
/* config_schema.c 里的静态 schema 字符串，本文件只读引用 */
extern const char *const woodland_ipc_config_schema_json;
static bool ipc_cmd_help(struct woodland_server *server, const char *args,
                         struct woodland_json *out);
static bool ipc_cmd_ping(struct woodland_server *server, const char *args,
                         struct woodland_json *out);
static bool ipc_cmd_magnifier(struct woodland_server *server, const char *args,
                              struct woodland_json *out);
static bool ipc_cmd_get_tree(struct woodland_server *server, const char *args,
                             struct woodland_json *out);
static bool ipc_cmd_get_focus(struct woodland_server *server, const char *args,
                              struct woodland_json *out);
static bool ipc_cmd_get_trace(struct woodland_server *server, const char *args,
                              struct woodland_json *out);
static bool ipc_cmd_get_listeners(struct woodland_server *server, const char *args,
                                  struct woodland_json *out);
static bool ipc_cmd_dump_scene(struct woodland_server *server, const char *args,
                               struct woodland_json *out);
static bool ipc_cmd_self_check(struct woodland_server *server, const char *args,
                               struct woodland_json *out);
static bool ipc_cmd_get_config(struct woodland_server *server, const char *args,
                               struct woodland_json *out);
static bool ipc_cmd_reload_config(struct woodland_server *server, const char *args,
                                  struct woodland_json *out);
static bool ipc_cmd_get_shortcuts(struct woodland_server *server, const char *args,
                                  struct woodland_json *out);
static bool ipc_cmd_get_config_files(struct woodland_server *server, const char *args,
                                     struct woodland_json *out);
static bool ipc_cmd_config_schema(struct woodland_server *server, const char *args,
                                  struct woodland_json *out);
static bool ipc_cmd_pixel(struct woodland_server *server, const char *args,
                          struct woodland_json *out);
static bool ipc_cmd_screenshot(struct woodland_server *server, const char *args,
                               struct woodland_json *out);
static bool ipc_cmd_wait(struct woodland_server *server, const char *args,
                         struct woodland_json *out);

static const char *const ping_names[] = {"ping", NULL};
static const char *const magnifier_names[] = {"magnifier", "get_magnifier", NULL};
static const char *const get_tree_names[] = {"get_tree", NULL};
static const char *const get_focus_names[] = {"get_focus", NULL};
static const char *const get_trace_names[] = {"get_trace", NULL};
static const char *const get_listeners_names[] = {"get_listeners", NULL};
static const char *const dump_scene_names[] = {"dump_scene", NULL};
static const char *const self_check_names[] = {"self_check", "self-check", NULL};
static const char *const get_config_names[] = {"get_config", "get-config", "config", NULL};
static const char *const reload_config_names[] = {"reload_config", "reload-config", "reload",
                                                  NULL};
static const char *const get_shortcuts_names[] = {"get_shortcuts", "shortcuts", NULL};
static const char *const get_config_files_names[] = {"get_config_files", "config-files", NULL};
static const char *const config_schema_names[] = {"config_schema", "config-schema", NULL};
static const char *const pixel_names[] = {"pixel", NULL};
static const char *const screenshot_names[] = {"screenshot", NULL};
static const char *const wait_names[] = {"wait", NULL};
static const char *const help_names[] = {"help", NULL};

static const struct ipc_command ipc_commands[] = {
    {ping_names, "liveness probe", ping_fields, IPC_FIELDS_LEN(ping_fields), ipc_cmd_ping},
    {magnifier_names, "accessibility magnifier state", magnifier_fields,
     IPC_FIELDS_LEN(magnifier_fields), ipc_cmd_magnifier},
    {get_tree_names, "full compositor state", get_tree_fields,
     IPC_FIELDS_LEN(get_tree_fields), ipc_cmd_get_tree},
    {get_focus_names, "who has focus and why (recorded vs keyboard)", get_focus_fields_doc,
     IPC_FIELDS_LEN(get_focus_fields_doc), ipc_cmd_get_focus},
    {get_trace_names, "recent state-change decisions (needs --trace)", get_trace_fields,
     IPC_FIELDS_LEN(get_trace_fields), ipc_cmd_get_trace},
    {get_listeners_names,
     "wl_listener registry: registration order is "
     "call order (see AGENTS.md pitfall 2)",
     get_listeners_fields, IPC_FIELDS_LEN(get_listeners_fields), ipc_cmd_get_listeners},
    {dump_scene_names, "wlr_scene graph as JSON (for drawn-but-invisible bugs)",
     dump_scene_fields, IPC_FIELDS_LEN(dump_scene_fields), ipc_cmd_dump_scene},
    {self_check_names, "invariant assertions (alias: self-check)", self_check_fields,
     IPC_FIELDS_LEN(self_check_fields), ipc_cmd_self_check},
    {get_config_names, "runtime configuration as JSON", get_config_fields,
     IPC_FIELDS_LEN(get_config_fields), ipc_cmd_get_config},
    {reload_config_names, "hot-reload configuration from file", reload_config_fields,
     IPC_FIELDS_LEN(reload_config_fields), ipc_cmd_reload_config},
    {get_shortcuts_names, "effective shortcut bindings (treeland-shortcut-manager)",
     get_shortcuts_fields, IPC_FIELDS_LEN(get_shortcuts_fields), ipc_cmd_get_shortcuts},
    {get_config_files_names,
     "config file paths with exists/loaded status (alias: config-files)",
     get_config_files_fields, IPC_FIELDS_LEN(get_config_files_fields), ipc_cmd_get_config_files},
    {config_schema_names, "JSON Schema of config.toml (alias: config-schema)",
     config_schema_fields, IPC_FIELDS_LEN(config_schema_fields), ipc_cmd_config_schema},
    {pixel_names, "sample one rendered pixel at layout coords with scene attribution",
     pixel_fields, IPC_FIELDS_LEN(pixel_fields), ipc_cmd_pixel},
    {screenshot_names,
     "sample a region (or output) with dominant colors and expected match",
     screenshot_fields, IPC_FIELDS_LEN(screenshot_fields), ipc_cmd_screenshot},
    {wait_names, "block until condition holds or timeout=<ms> expires", wait_fields,
     IPC_FIELDS_LEN(wait_fields), ipc_cmd_wait},
    {help_names, "this response", help_fields, IPC_FIELDS_LEN(help_fields), ipc_cmd_help},
};

/* ==================== JSON 拼装小工具 ==================== */

/*
 * 逗号自动管理的对象写入器已经提升为公共设施（util/json.h 的
 * woodland_json_obj_*），这里只剩领域特定的字段助手：
 * 盒子写成 [x,y,w,h]、视图引用写成 id 或 null、贴边写成字符串数组。
 */

/* 盒子：jq 里 .outer[2] 就是宽，比 {x,y,w,h} 好取 */
static void obj_box(struct woodland_json_obj *obj, const char *key, const struct wlr_box *box)
{
    int values[4] = {box->x, box->y, box->width, box->height};
    woodland_json_obj_key(obj, key);
    woodland_json_int_array(obj->json, values, 4);
}

/* 颜色写成 #rrggbb：jq 里能直接喂给 ImageMagick / CSS，比十进制好读 */
static void obj_hex(struct woodland_json_obj *obj, const char *key, uint32_t rgb)
{
    char buf[8];
    snprintf(buf, sizeof(buf), "#%06x", rgb & 0xFFFFFFu);
    woodland_json_obj_str(obj, key, buf);
}

/* 视图引用：写成 id，没有则 null（比指针好读，也能跨进程用） */
static void obj_view_id(struct woodland_json_obj *obj, const char *key,
                        const struct woodland_view *view)
{
    woodland_json_obj_key(obj, key);
    if (view) {
        woodland_json_int(obj->json, view->id);
    } else {
        woodland_json_raw(obj->json, "null");
    }
}

static const char *view_kind(const struct woodland_view *view)
{
    return view->type == WOODLAND_VIEW_XWAYLAND ? "x11" : "xdg";
}

/*
 * tag 的分类名。与 treeland 协议里的 tag 字面量一一对应，方便在 wctl 输出里
 * 直接和客户端代码里的字符串对上；未归类返回 null（JSON null，不是空串）。
 */
static const char *view_tag_kind_name(enum woodland_view_tag_kind kind)
{
    switch (kind) {
    case WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY:
        return "privileged_overlay";
    case WOODLAND_VIEW_TAG_SNAP_MASK:
        return "snap_mask";
    case WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL:
        return "im_candidate_panel";
    case WOODLAND_VIEW_TAG_NONE:
        break;
    }
    return NULL;
}

/* 窗口实际被 reparent 进的专用场景树；未归类返回 null（仍留在工作区树里） */
static const char *view_special_layer_name(enum woodland_view_tag_kind kind)
{
    switch (kind) {
    case WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY:
        return "privileged_overlay_tree";
    case WOODLAND_VIEW_TAG_SNAP_MASK:
        return "snap_mask_tree";
    case WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL:
        return "popup_tree";
    case WOODLAND_VIEW_TAG_NONE:
        break;
    }
    return NULL;
}

/* layer scope 分类名；未参与特判返回 null */
static const char *layer_scope_name(enum woodland_layer_scope scope)
{
    switch (scope) {
    case WOODLAND_LAYER_SCOPE_DESKTOP:
        return "desktop";
    case WOODLAND_LAYER_SCOPE_LAUNCHPAD:
        return "launchpad";
    case WOODLAND_LAYER_SCOPE_QUICK_LAUNCHPAD:
        return "quick-launchpad";
    case WOODLAND_LAYER_SCOPE_NONE:
        break;
    }
    return NULL;
}

/*
 * 规则求值结果：三态值用 "true"/"false"/"unset" 三个字符串导出。
 *
 * 为什么不导出成 bool：UNSET（规则没提）与 FALSE（规则明确要求关闭）在
 * 语义上完全不同，压成 bool 会让"这条规则到底管不管这个属性"不可见。
 * source 里带规则下标与 priority，是 wctl rules explain 的同一份数据来源。
 */
static void obj_rule_policy(struct woodland_json_obj *obj,
                            const struct woodland_view_policy *p)
{
    woodland_json_obj_str(obj, "policy_floating", woodland_tri_name(p->floating));
    woodland_json_obj_str(obj, "policy_maximized", woodland_tri_name(p->maximized));
    woodland_json_obj_str(obj, "policy_fullscreen", woodland_tri_name(p->fullscreen));
    woodland_json_obj_str(obj, "policy_minimized", woodland_tri_name(p->minimized));
    woodland_json_obj_str(obj, "policy_always_on_top",
                          woodland_tri_name(p->always_on_top));
    woodland_json_obj_str(obj, "policy_skip_taskbar",
                          woodland_tri_name(p->skip_taskbar));

    const char *deco = NULL;
    switch (p->decoration) {
    case WOODLAND_RULE_DECO_SERVER:
        deco = "server";
        break;
    case WOODLAND_RULE_DECO_CLIENT:
        deco = "client";
        break;
    case WOODLAND_RULE_DECO_NONE:
        deco = "none";
        break;
    case WOODLAND_RULE_DECO_UNSET:
        break;
    }
    woodland_json_obj_str(obj, "policy_decoration", deco);

    woodland_json_obj_bool(obj, "rules_matched", p->any_matched);
    woodland_json_obj_int(obj, "rules_matched_count", (int)p->matched_count);
}

/* 贴边位掩码 → 字符串数组（left/right/top/bottom） */
static void obj_snapped(struct woodland_json_obj *obj, uint32_t edges)
{
    static const struct {
        uint32_t edge;
        const char *name;
    } names[] = {
        {WLR_EDGE_LEFT, "left"},
        {WLR_EDGE_RIGHT, "right"},
        {WLR_EDGE_TOP, "top"},
        {WLR_EDGE_BOTTOM, "bottom"},
    };
    woodland_json_obj_key(obj, "snapped");
    /* arr 和 obj 共享同一个底层 woodland_json：sep 写分隔符、
     * string 写值，各自经自己的游标记状态，落点却是同一处 */
    struct woodland_json_arr arr;
    woodland_json_arr_open(&arr, obj->json);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!(edges & names[i].edge)) {
            continue;
        }
        woodland_json_arr_sep(&arr);
        woodland_json_string(obj->json, names[i].name);
    }
    woodland_json_arr_close(&arr);
}

static const char *view_output_name(struct woodland_view *view)
{
    if (!view->server || !view->server->output_layout) {
        return NULL;
    }
    struct woodland_output *wo = woodland_output_for_view(view);
    if (!wo || !wo->wlr_output) {
        return NULL;
    }
    return wo->wlr_output->name;
}

/* ==================== get_tree ==================== */

static void write_focus_fields(struct woodland_server *server, struct woodland_json_obj *obj);

/* 只写值（数组），"outputs" 这个 key 由调用方负责 */
static void append_outputs(struct woodland_server *server, struct woodland_json *out)
{
    struct woodland_json_arr arr;
    woodland_json_arr_open(&arr, out);

    struct woodland_output *wo;
    wl_list_for_each(wo, &server->outputs, link)
    {
        if (!wo->wlr_output) {
            continue;
        }
        woodland_json_arr_sep(&arr);

        struct woodland_json_obj obj;
        woodland_json_obj_open(&obj, out);
        woodland_json_obj_str(&obj, "name", wo->wlr_output->name);
        woodland_json_obj_str(&obj, "uuid", wo->uuid[0] ? wo->uuid : NULL);
        woodland_json_obj_bool(&obj, "enabled", wo->wlr_output->enabled);

        if (server->output_layout) {
            struct wlr_box box = {0};
            wlr_output_layout_get_box(server->output_layout, wo->wlr_output, &box);
            obj_box(&obj, "box", &box);
            struct wlr_box area = {0};
            woodland_output_workarea(wo, &area);
            obj_box(&obj, "workarea", &area);
        }
        woodland_json_obj_int(&obj, "width", wo->wlr_output->width);
        woodland_json_obj_int(&obj, "height", wo->wlr_output->height);
        woodland_json_obj_int(&obj, "scale", (int)(wo->wlr_output->scale * 1000.0f));
        woodland_json_obj_bool(&obj, "tearing_allowed",
                               woodland_output_get_tearing_allowance(wo));
        woodland_json_obj_close(&obj);
    }
    woodland_json_arr_close(&arr);
}

/* 只写值（对象），"workspace" 这个 key 由调用方负责 */
static void append_workspace(struct woodland_server *server, struct woodland_json *out)
{
    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_str(&obj, "current",
                          server->active_workspace ? server->active_workspace->name : NULL);
    woodland_json_obj_str(&obj, "current_id",
                          server->active_workspace ? server->active_workspace->id : NULL);

    woodland_json_obj_key(&obj, "all");
    struct woodland_json_arr arr;
    woodland_json_arr_open(&arr, out);
    struct woodland_workspace *ws;
    struct woodland_workspace_group *group = server->active_group;
    if (group) {
        wl_list_for_each(ws, &group->workspaces, group_link)
        {
            woodland_json_arr_sep(&arr);
            woodland_json_string(out, ws->name);
        }
    }
    woodland_json_arr_close(&arr);

    woodland_json_obj_key(&obj, "all_ids");
    woodland_json_arr_open(&arr, out);
    if (group) {
        wl_list_for_each(ws, &group->workspaces, group_link)
        {
            woodland_json_arr_sep(&arr);
            woodland_json_string(out, ws->id);
        }
    }
    woodland_json_arr_close(&arr);

    /*
     * 每工作区各自一个布局，所以按工作区逐个给出（而不是一个全局值）。
     * 顺序与 all / all_ids 一致。
     */
    woodland_json_obj_key(&obj, "layouts");
    woodland_json_arr_open(&arr, out);
    if (group) {
        wl_list_for_each(ws, &group->workspaces, group_link)
        {
            woodland_json_arr_sep(&arr);
            woodland_json_string(out, woodland_layout_mode_name(
                                          woodland_layout_mode(&ws->layout)));
        }
    }
    woodland_json_arr_close(&arr);

    woodland_json_obj_str(&obj, "current_layout",
                          server->active_workspace
                              ? woodland_layout_mode_name(
                                    woodland_layout_mode(&server->active_workspace->layout))
                              : NULL);
    woodland_json_obj_close(&obj);
}

static void append_view_details(struct woodland_server *server, struct woodland_view *view, int z,
                                struct woodland_json *out)
{
    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_int(&obj, "id", view->id);
    woodland_json_obj_str(&obj, "kind", view_kind(view));
    woodland_json_obj_int(&obj, "z", z);
    woodland_json_obj_str(&obj, "title", view->title);
    woodland_json_obj_str(&obj, "app_id", view->app_id);
    /* xdg-toplevel-tag：协议层只记录不使用，靠这里才看得见 */
    woodland_json_obj_str(&obj, "tag", view->tag);
    /*
     * tag_kind 是 tag 的分类结果（决定层级、场景树、是否参与焦点/平铺），
     * 与原始字符串分开导出：tag 是客户端给的字面量，tag_kind 是合成器
     * 认出来的语义，排查"为什么这个窗口被塞进 privileged_overlay 树"时
     * 必须看后者。special_layer 是它实际落到的场景树，未归类时为 null。
     */
    woodland_json_obj_str(&obj, "tag_kind", view_tag_kind_name(view->tag_kind));
    woodland_json_obj_str(&obj, "special_layer", view_special_layer_name(view->tag_kind));
    woodland_json_obj_str(&obj, "workspace", view->workspace ? view->workspace->name : NULL);
    woodland_json_obj_str(&obj, "workspace_id",
                          view->workspace ? view->workspace->id : NULL);

    const char *output = view_output_name(view);
    woodland_json_obj_str(&obj, "output", output);

    woodland_json_obj_str(&obj, "lifecycle",
                          woodland_view_lifecycle_name(woodland_view_lifecycle(view)));
    woodland_json_obj_bool(&obj, "mapped", view->mapped);
    woodland_json_obj_bool(&obj, "placed", view->placed);
    woodland_json_obj_str(&obj, "mode", woodland_view_mode_name(view->presentation.mode));
    woodland_json_obj_bool(&obj, "minimized", woodland_view_is_minimized(view));
    woodland_json_obj_bool(&obj, "maximized", woodland_view_is_maximized(view));
    woodland_json_obj_bool(&obj, "fullscreen", woodland_view_is_fullscreen(view));
    woodland_json_obj_bool(&obj, "always_on_top", view->always_on_top);
    woodland_json_obj_bool(&obj, "attention", view->attention);
    woodland_json_obj_int(&obj, "layer", (int)woodland_view_get_layer(view));
    woodland_json_obj_bool(&obj, "override_redirect", view->override_redirect);
    woodland_json_obj_bool(&obj, "csd", view->deco_csd);
    /*
     * 协商结果与策略位要分开看：平铺成员即使策略位是 CSD 也会回 SERVER_SIDE
     * （让客户端撤掉自绘标题栏，而合成器并不画 SSD）。只看 csd 会误判成
     * "客户端还在自己画标题栏"。
     */
    woodland_json_obj_str(&obj, "deco_mode",
                          woodland_view_decoration_mode(view) ==
                                  WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                              ? "client_side"
                              : "server_side");
    woodland_json_obj_bool(&obj, "tiled", woodland_layout_view_is_tiled(view));
    woodland_json_obj_bool(&obj, "focused", server->focused_view == view);
    woodland_json_obj_bool(&obj, "activated", view->activated);
    woodland_json_obj_bool(&obj, "focusable", woodland_view_focusable(view));
    /*
     * "恢复之后能不能聚焦"：最小化的窗口 focusable=false 但 restorable=true。
     * 这条是 Alt+Tab 候选集与 self_check 的判据，单独导出来，省得排查
     * "为什么面板里有这一行 / 为什么自检红了"时还要人肉推条件。
     */
    woodland_json_obj_bool(&obj, "restorable", woodland_view_restorable(view));
    woodland_json_obj_bool(&obj, "scene_visible",
                           view->scene_tree && woodland_view_root_node(view)->enabled);
    woodland_json_obj_bool(&obj, "tearing", view->tearing_hint == WOODLAND_TEARING_ASYNC);
    obj_view_id(&obj, "parent", view->parent);
    /*
     * 规则求值结果是"窗口应该处于什么状态"的权威记录：policy 里的三态值
     * 直接反映规则文件，而不是当前实际状态（用户手动最大化一个 floating
     * 窗口后，policy.floating 仍是 true）——两者必须分开导出，否则
     * "为什么这条规则没生效"根本无从判断。
     */
    obj_rule_policy(&obj, &view->policy);
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND && view->scene_surface && view->scene_surface->buffer) {
        const char *sf_str = (view->scene_surface->buffer->filter_mode == WLR_SCALE_FILTER_NEAREST)
                                 ? "nearest"
                                 : "bilinear";
        woodland_json_obj_str(&obj, "scale_filter", sf_str);
    }
#endif

    /*
     * treeland-foreign-toplevel-manager-v3 眼里的这个窗口：identifier 是
     * 客户端用来指代窗口的稳定值，handles 是"有几个客户端各拿了一份"。
     * 协议层没建起来时这里只有 {"tracked": false}。
     */
    woodland_json_obj_key(&obj, "foreign_toplevel");
    woodland_protocol_toplevel_view_status(view, out);
    const struct wlr_security_context_v1_state *sec_ctx =
        woodland_protocol_view_security_context(server, view);
    woodland_json_obj_key(&obj, "security_context");
    struct woodland_json_obj sec_obj;
    woodland_json_obj_open(&sec_obj, out);
    woodland_json_obj_bool(&sec_obj, "sandboxed", sec_ctx != NULL);
    if (sec_ctx) {
        woodland_json_obj_str(&sec_obj, "sandbox_engine", sec_ctx->sandbox_engine);
        woodland_json_obj_str(&sec_obj, "app_id", sec_ctx->app_id);
        woodland_json_obj_str(&sec_obj, "instance_id", sec_ctx->instance_id);
    }
    woodland_json_obj_close(&sec_obj);

    woodland_json_obj_key(&obj, "dde_shell");
    woodland_protocol_dde_shell_view_status(view, out);

    struct wlr_box outer = {0};
    woodland_view_outer_box(view, &outer);
    obj_box(&obj, "outer", &outer);

    /* 内容矩形换算到布局坐标：调用方不用再关心 scene_tree 原点是内容原点 */
    struct wlr_box content = {0};
    woodland_view_content_box(view, &content);
    if (view->scene_tree) {
        content.x += view->scene_tree->node.x;
        content.y += view->scene_tree->node.y;
    }
    obj_box(&obj, "content", &content);
    /* 几何动画的渲染偏移（root_tree 位置），静止时 [0,0]；逻辑几何见 outer/content */
    {
        int anim_off[2] = {view->root_tree ? view->root_tree->node.x : 0,
                           view->root_tree ? view->root_tree->node.y : 0};
        woodland_json_obj_key(&obj, "anim_offset");
        woodland_json_int_array(out, anim_off, 2);
    }

    woodland_json_obj_key(&obj, "ssd");
    struct woodland_json_obj ssd;
    woodland_json_obj_open(&ssd, out);
    woodland_json_obj_bool(&ssd, "present", view->ssd != NULL);
    woodland_json_obj_bool(&ssd, "active", woodland_ssd_is_active(view));
    struct woodland_ssd_margins margins = {0};
    woodland_ssd_get_margins(view, &margins);
    int margin_values[4] = {margins.left, margins.top, margins.right, margins.bottom};
    woodland_json_obj_key(&ssd, "margins");
    woodland_json_int_array(out, margin_values, 4);

    /*
     * 最终生效的 SSD 颜色。像素断言拿它当基准，不在脚本里抄十六进制——
     * 抄一份就得靠人肉同步，改色板时 CI 会红在"找不到标题栏像素"上。
     */
    struct woodland_ssd_palette palette = {0};
    woodland_ssd_get_palette(view, &palette);
    woodland_json_obj_key(&ssd, "palette");
    struct woodland_json_obj pal;
    woodland_json_obj_open(&pal, out);
    woodland_json_obj_bool(&pal, "dark", palette.dark);
    obj_hex(&pal, "titlebar_active", palette.titlebar_active);
    obj_hex(&pal, "titlebar_inactive", palette.titlebar_inactive);
    obj_hex(&pal, "border_active", palette.border_active);
    obj_hex(&pal, "border_inactive", palette.border_inactive);
    woodland_json_obj_close(&pal);
    woodland_json_obj_close(&ssd);

    woodland_json_obj_key(&obj, "icon");
    struct woodland_json_obj icon_obj;
    woodland_json_obj_open(&icon_obj, out);
    woodland_json_obj_str(&icon_obj, "client_name", view->icon.name);
    woodland_json_obj_int(&icon_obj, "client_buffers", (long long)view->icon.buffer_count);
    woodland_json_obj_str(&icon_obj, "source", woodland_icon_source_name(view->icon.last_source));
    woodland_json_obj_close(&icon_obj);

    /*
     * treeland-decoration 的每窗口覆盖。只回"客户端接管了什么"：
     * 没 set 过的属性不出现（协议里每个属性都是 opt-in），这样
     * `jq '.views[0].deco'` 一眼能看出这个窗口被改了什么。
     */
    woodland_json_obj_key(&obj, "deco");
    struct woodland_json_obj deco;
    woodland_json_obj_open(&deco, out);
    woodland_json_obj_bool(&deco, "managed", view->ssd_overrides.managed);
    if (view->ssd_overrides.titlebar_set) {
        woodland_json_obj_str(&deco, "titlebar",
                              view->ssd_overrides.titlebar_hidden ? "hidden" : "shown");
    }
    if (view->ssd_overrides.border_set) {
        int rgba[4] = {(int)(view->ssd_overrides.border_rgba >> 24) & 0xFF,
                       (int)(view->ssd_overrides.border_rgba >> 16) & 0xFF,
                       (int)(view->ssd_overrides.border_rgba >> 8) & 0xFF,
                       (int)view->ssd_overrides.border_rgba & 0xFF};
        woodland_json_obj_int(&deco, "border_width", view->ssd_overrides.border_width);
        woodland_json_obj_key(&deco, "border_rgba");
        woodland_json_int_array(out, rgba, 4);
    }
    if (view->ssd_overrides.corner_radius_set) {
        woodland_json_obj_int(&deco, "corner_radius", view->ssd_overrides.corner_radius);
    }
    if (view->ssd_overrides.shadow_set) {
        int offset[2] = {view->ssd_overrides.shadow_dx, view->ssd_overrides.shadow_dy};
        int rgba[4] = {(int)(view->ssd_overrides.shadow_rgba >> 24) & 0xFF,
                       (int)(view->ssd_overrides.shadow_rgba >> 16) & 0xFF,
                       (int)(view->ssd_overrides.shadow_rgba >> 8) & 0xFF,
                       (int)view->ssd_overrides.shadow_rgba & 0xFF};
        woodland_json_obj_int(&deco, "shadow_radius", view->ssd_overrides.shadow_radius);
        woodland_json_obj_key(&deco, "shadow_offset");
        woodland_json_int_array(out, offset, 2);
        woodland_json_obj_key(&deco, "shadow_rgba");
        woodland_json_int_array(out, rgba, 4);
    }
    /* 真正会改变画面的属性：没接 scenefx 时圆角/阴影只记录，别在断言里当它们生效 */
    woodland_json_obj_key(&deco, "rendered");
    struct woodland_json_arr rendered;
    woodland_json_arr_open(&rendered, out);
    /* CSD 窗口（没有协商到服务端装饰）：值照记，但一律不渲染 */
    const bool ssd_on = !woodland_view_uses_csd(view);
    if (ssd_on && view->ssd_overrides.border_set) {
        woodland_json_arr_sep(&rendered);
        woodland_json_string(out, "border");
    }
    if (ssd_on && view->ssd_overrides.titlebar_set) {
        woodland_json_arr_sep(&rendered);
        woodland_json_string(out, "titlebar");
    }
#if WOODLAND_HAVE_EFFECTS
    if (ssd_on && view->ssd_overrides.corner_radius_set &&
        woodland_effect_server_enabled(view->server)) {
        woodland_json_arr_sep(&rendered);
        woodland_json_string(out, "corner_radius");
    }
    if (ssd_on && view->ssd_overrides.shadow_set &&
        woodland_effect_server_enabled(view->server)) {
        woodland_json_arr_sep(&rendered);
        woodland_json_string(out, "shadow");
    }
#endif
    woodland_json_arr_close(&rendered);
    woodland_json_obj_close(&deco);

    /* ext-background-effect 的已提交状态：blur 为真才真的有模糊 */
    woodland_json_obj_key(&obj, "bg_effect");
    struct woodland_json_obj bg;
    woodland_json_obj_open(&bg, out);
    woodland_json_obj_bool(&bg, "blur", view->effect.blur);
    int blur_box[4] = {view->effect.blur_region.x, view->effect.blur_region.y,
                       view->effect.blur_region.width, view->effect.blur_region.height};
    woodland_json_obj_key(&bg, "region");
    woodland_json_int_array(out, blur_box, 4);
    woodland_json_obj_close(&bg);

    int min_w = 0, min_h = 0, max_w = 0, max_h = 0;
    woodland_view_size_limits(view, &min_w, &min_h, &max_w, &max_h);
    int limits[4] = {min_w, min_h, max_w, max_h};
    woodland_json_obj_key(&obj, "limits");
    woodland_json_int_array(out, limits, 4);

    obj_snapped(&obj, view->snapped_edges);
    woodland_json_obj_close(&obj);
}

/*
 * 拖拽状态。
 *
 * 为什么值得进 get_tree：拖拽的 bug 全是"掉错了窗口""图标没跟手"这类
 * 时序问题，录屏数像素既慢又说不清。一行 JSON 直接给出 active / 图标
 * 尺寸 / 光标下是谁，够定位九成问题。
 */
static void append_dnd(struct woodland_server *server, struct woodland_json *out)
{
    const struct woodland_dnd *dnd = &server->dnd;
    bool active = dnd->drag != NULL;

    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_bool(&obj, "active", active);
    woodland_json_obj_bool(&obj, "dropped", active && dnd->drag->dropped);

    /* 图标尺寸取 surface 当前状态：客户端还没贴 buffer 时是 0x0 */
    const struct wlr_surface *icon_surface =
        (active && dnd->drag->icon) ? dnd->drag->icon->surface : NULL;
    woodland_json_obj_key(&obj, "icon");
    struct woodland_json_obj icon;
    woodland_json_obj_open(&icon, out);
    woodland_json_obj_int(&icon, "width", icon_surface ? icon_surface->current.width : 0);
    woodland_json_obj_int(&icon, "height", icon_surface ? icon_surface->current.height : 0);
    woodland_json_obj_bool(&icon, "visible", dnd->icon.tree && dnd->icon.tree->node.enabled);
    woodland_json_obj_close(&icon);

    /*
     * 投放目标：先看 toplevel（app_id 比标题稳定），再看 layer surface
     * （拖到 panel/Dock 上时没有 app_id，用 namespace 认人）。
     */
    const char *target = NULL;
    struct wlr_surface *target_surface = (active && dnd->drag) ? dnd->drag->focus : NULL;
    struct woodland_view *view = woodland_view_from_surface(target_surface);
    if (view) {
        target = (view->app_id && view->app_id[0]) ? view->app_id : view->title;
    } else if (target_surface) {
        struct wlr_layer_surface_v1 *layer =
            wlr_layer_surface_v1_try_from_wlr_surface(target_surface);
        if (layer) {
            target = layer->namespace;
        }
    }
    woodland_json_obj_str(&obj, "target", target);
    woodland_json_obj_close(&obj);
}

static void ipc_get_tree(struct woodland_server *server, struct woodland_json *out)
{
    /* first=false：ok/cmd 前缀已经手写，后面的字段自动带前置逗号 */
    struct woodland_json_obj obj = {.json = out, .first = false};
    woodland_json_raw(out, "{\"ok\":true,\"cmd\":\"get_tree\"");
    woodland_json_obj_int(&obj, "schema_version", WOODLAND_IPC_SCHEMA_VERSION);
    woodland_json_obj_int(&obj, "pid", (long long)getpid());
    woodland_json_obj_str(&obj, "ipc", woodland_ipc_path(server));
    woodland_json_obj_str(&obj, "placement_policy",
                          woodland_placement_policy_name(server->placement_policy));
    woodland_json_obj_bool(&obj, "self_check", woodland_selfcheck_enabled(server));
    /* 这台合成器此刻会不会画圆角/模糊：脚本据此决定 deco.rendered 的期望值。
     * 编译期开关（-Deffects）只决定 scenefx 是否参与链接，这里是 [effects]
     * enabled 的实时值。 */
#if WOODLAND_HAVE_EFFECTS
    woodland_json_obj_bool(&obj, "effects", woodland_effect_server_enabled(server));
    woodland_json_obj_bool(&obj, "effects_blur",
                           woodland_effect_server_blur_enabled(server));
#else
    (void)server;
    woodland_json_obj_bool(&obj, "effects", false);
    woodland_json_obj_bool(&obj, "effects_blur", false);
#endif

    woodland_json_obj_key(&obj, "outputs");
    append_outputs(server, out);
    woodland_json_obj_key(&obj, "workspace");
    append_workspace(server, out);

    /* 协议本身无状态，这四项只是"最近一次 trigger 被怎么处置"的诊断记录 */
    bool action_available = false;
    uint32_t action_count = 0;
    uint32_t action_last = 0;
    const char *action_outcome = NULL;
    woodland_protocol_compositor_action_status(server, &action_available, &action_count,
                                                &action_last, &action_outcome);
    woodland_json_obj_key(&obj, "compositor_action");
    struct woodland_json_obj action_obj;
    woodland_json_obj_open(&action_obj, out);
    woodland_json_obj_bool(&action_obj, "available", action_available);
    woodland_json_obj_int(&action_obj, "trigger_count", action_count);
    woodland_json_obj_int(&action_obj, "last_action", action_last);
    woodland_json_obj_str(&action_obj, "last_outcome", action_outcome);
    woodland_json_obj_close(&action_obj);

    woodland_json_obj_key(&obj, "shortcut_manager");
    woodland_protocol_shortcut_status(server, out);

    /* 用户级外观：既是最新值，也是"哪几条只记录不渲染"的唯一可查处 */
    woodland_json_obj_key(&obj, "appearance");
    woodland_protocol_appearance_status(server, out);

    woodland_json_obj_key(&obj, "toplevel_manager");
    woodland_protocol_toplevel_status(server, out);
    woodland_json_obj_key(&obj, "security_context");
    woodland_protocol_security_context_status(server, out);
    /* X11 摆位：bind 数、累计成败、最近一次请求的目标与处置 */
    woodland_json_obj_key(&obj, "xwindow_control");
    woodland_protocol_xwindow_control_status(server, out);
    woodland_json_obj_key(&obj, "remote_subsurface");
    woodland_protocol_remote_subsurface_status(server, out);
    woodland_json_obj_key(&obj, "dde_shell");
    woodland_protocol_dde_shell_status(server, out);
    woodland_json_obj_key(&obj, "wine_window_management");
    woodland_protocol_wine_wm_status(server, out);
    woodland_json_obj_key(&obj, "wine_window_state");
    woodland_protocol_wine_state_status(server, out);


    woodland_json_obj_key(&obj, "focus");
    struct woodland_json_obj focus_obj;
    woodland_json_obj_open(&focus_obj, out);
    write_focus_fields(server, &focus_obj);
    woodland_json_obj_close(&focus_obj);
    woodland_json_obj_key(&obj, "snap_preview");
    woodland_snap_preview_status(server, out);
    woodland_json_obj_key(&obj, "dnd");
    append_dnd(server, out);
    woodland_json_obj_key(&obj, "window_menu");
    woodland_window_menu_status(server, out);
    woodland_json_obj_key(&obj, "multitask_view");
    woodland_multitask_view_status(server, out);
    woodland_json_obj_key(&obj, "window_switcher");
    woodland_window_switcher_status(server, out);
    woodland_json_obj_key(&obj, "show_desktop");
    woodland_show_desktop_status(server, out);


    woodland_json_obj_key(&obj, "views");
    struct woodland_json_arr arr;
    woodland_json_arr_open(&arr, out);
    int count = 0;
    int z = 0;
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        woodland_json_arr_sep(&arr);
        count++;
        append_view_details(server, view, z++, out);
    }
    woodland_json_arr_close(&arr);
    woodland_json_obj_int(&obj, "count", count);

    /* layer-shell 面板：namespace 与 scope 都导出，scope 决定层内 z 序特判 */
    woodland_json_obj_key(&obj, "layer_surfaces");
    struct woodland_json_arr larr;
    woodland_json_arr_open(&larr, out);
    struct woodland_output *loutput;
    wl_list_for_each(loutput, &server->outputs, link)
    {
        for (int li = 0; li < 4; li++) {
            struct wlr_scene_tree *tree = loutput->layer_tree[li];
            if (!tree) {
                continue;
            }
            struct wlr_scene_node *node;
            wl_list_for_each(node, &tree->children, link)
            {
                struct woodland_layer_surface *ls = node->data;
                if (!ls || !ls->layer_surface) {
                    continue;
                }
                woodland_json_arr_sep(&larr);
                struct woodland_json_obj lo;
                woodland_json_obj_open(&lo, out);
                woodland_json_obj_str(&lo, "namespace", ls->layer_surface->namespace);
                woodland_json_obj_str(&lo, "output", loutput->wlr_output->name);
                woodland_json_obj_int(&lo, "layer", li);
                /*
                 * scope 是层内 z 序的特判分类（desktop 抬到 Background 最上、
                 * launchpad 压到 Top 最下）。它由 namespace 在 map 时固定，
                 * 所以这里输出的是"生效值"而不是重新解析的结果。
                 */
                woodland_json_obj_str(&lo, "scope", layer_scope_name(ls->scope));
                woodland_json_obj_bool(&lo, "mapped", ls->mapped);
                woodland_json_obj_close(&lo);
            }
        }
    }
    woodland_json_arr_close(&larr);
    woodland_json_obj_close(&obj);
}

/* ==================== get_focus ==================== */

/*
 * 焦点字段。抽成"往已有对象里写字段"的形式，get_tree 里嵌成
 * "focus": {...}，get_focus 则直接摊在顶层——两边永远说同一套字段。
 */
static void write_focus_fields(struct woodland_server *server, struct woodland_json_obj *obj)
{
    struct woodland_view *focused = woodland_focus_current(server);
    struct woodland_view *keyboard_view = NULL;
    if (server->seat) {
        keyboard_view = woodland_view_from_surface(server->seat->keyboard_state.focused_surface);
    }

    obj_view_id(obj, "view", focused);
    obj_view_id(obj, "recorded_view", server->focused_view);
    obj_view_id(obj, "keyboard_view", keyboard_view);
    obj_view_id(obj, "pointer_view",
                server->seat ? woodland_view_from_surface(server->seat->pointer_state.focused_surface)
                             : NULL);
    woodland_json_obj_bool(obj, "keyboard_focused",
                           server->seat && server->seat->keyboard_state.focused_surface);
    woodland_json_obj_str(obj, "layer",
                          server->focused_layer ? server->focused_layer->namespace : NULL);
    woodland_json_obj_bool(obj, "seat", server->seat != NULL);
    woodland_json_obj_str(obj, "title", focused ? focused->title : NULL);
}

static void ipc_get_focus(struct woodland_server *server, struct woodland_json *out)
{
    woodland_json_raw(out, "{\"ok\":true,\"cmd\":\"get_focus\"");
    /* first=false：沿用已经写了一半的顶层对象，字段会带前置逗号 */
    struct woodland_json_obj obj = {.json = out, .first = false};
    write_focus_fields(server, &obj);
    woodland_json_raw(out, "}");
}

/* ==================== dump_scene ==================== */

struct scene_dump_ctx {
    struct woodland_json *out;
    int nodes;
    int max_nodes;
    int max_depth;
};

static void dump_node(struct scene_dump_ctx *ctx, struct wlr_scene_node *node, int depth)
{
    struct woodland_json *out = ctx->out;
    if (!node || ctx->nodes >= ctx->max_nodes) {
        return;
    }
    ctx->nodes++;

    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    switch (node->type) {
    case WLR_SCENE_NODE_TREE:
        woodland_json_obj_str(&obj, "type", "tree");
        break;
    case WLR_SCENE_NODE_RECT:
        woodland_json_obj_str(&obj, "type", "rect");
        break;
    case WLR_SCENE_NODE_BUFFER:
        woodland_json_obj_str(&obj, "type", "buffer");
        break;
#if WOODLAND_HAVE_EFFECTS
    /*
     * 模糊节点只在客户端声明了 blur 时才存在。dump_scene 是排查"画了但看不见"
     * 的第一现场，所以宁可把 blur 节点的尺寸/四角也吐出来，也不要让它掉进
     * unknown——那样看起来像节点根本没建。
     */
    case WLR_SCENE_NODE_BLUR:
        woodland_json_obj_str(&obj, "type", "blur");
        break;
    case WLR_SCENE_NODE_OPTIMIZED_BLUR:
        woodland_json_obj_str(&obj, "type", "optimized_blur");
        break;
    case WLR_SCENE_NODE_SHADOW:
        woodland_json_obj_str(&obj, "type", "shadow");
        break;
#endif
    default:
        woodland_json_obj_str(&obj, "type", "unknown");
        break;
    }
    woodland_json_obj_bool(&obj, "enabled", node->enabled);
    woodland_json_obj_int(&obj, "x", node->x);
    woodland_json_obj_int(&obj, "y", node->y);

    if (node->type == WLR_SCENE_NODE_RECT) {
        struct wlr_scene_rect *rect = wlr_scene_rect_from_node(node);
        woodland_json_obj_int(&obj, "w", rect->width);
        woodland_json_obj_int(&obj, "h", rect->height);
        /* 颜色按 0-255 给，和人眼/截图工具对得上（内部是 linear float） */
        const float *color = woodland_scene_rect_color(rect);
        int rgba[4];
        for (int i = 0; i < 4; i++) {
            float c = color[i];
            rgba[i] = (int)(c * 255.0f + 0.5f);
        }
        woodland_json_obj_key(&obj, "rgba");
        woodland_json_int_array(out, rgba, 4);
#if WOODLAND_HAVE_EFFECTS
        /*
         * 圆角描边的两半：外圆角 + 挖空内框。边框"看着还是直角"时先看这里
         * ——只在 1px 细条上设 corners 会被尺寸 clamp 掉，必须有 clip 才是描边。
         */
        int corners[4] = {rect->corners.top_left, rect->corners.top_right,
                          rect->corners.bottom_right, rect->corners.bottom_left};
        woodland_json_obj_key(&obj, "corners");
        woodland_json_int_array(out, corners, 4);
        woodland_json_obj_key(&obj, "clip");
        struct woodland_json_obj clip;
        woodland_json_obj_open(&clip, out);
        woodland_json_obj_int(&clip, "x", rect->clipped_region.area.x);
        woodland_json_obj_int(&clip, "y", rect->clipped_region.area.y);
        woodland_json_obj_int(&clip, "w", rect->clipped_region.area.width);
        woodland_json_obj_int(&clip, "h", rect->clipped_region.area.height);
        int clip_corners[4] = {
            rect->clipped_region.corners.top_left, rect->clipped_region.corners.top_right,
            rect->clipped_region.corners.bottom_right, rect->clipped_region.corners.bottom_left};
        woodland_json_obj_key(&clip, "corners");
        woodland_json_int_array(out, clip_corners, 4);
        woodland_json_obj_close(&clip);
#endif
    } else if (node->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
        woodland_json_obj_int(&obj, "w", buffer->dst_width);
        woodland_json_obj_int(&obj, "h", buffer->dst_height);
        woodland_json_obj_int(&obj, "opacity", (int)(buffer->opacity * 100.0f + 0.5f));
        woodland_json_obj_bool(&obj, "has_buffer", buffer->buffer != NULL);
#if WOODLAND_HAVE_EFFECTS
        int corners[4] = {buffer->corners.top_left, buffer->corners.top_right,
                          buffer->corners.bottom_right, buffer->corners.bottom_left};
        woodland_json_obj_key(&obj, "corners");
        woodland_json_int_array(out, corners, 4);
#endif
    }
#if WOODLAND_HAVE_EFFECTS
    else if (node->type == WLR_SCENE_NODE_BLUR) {
        struct wlr_scene_blur *blur = wlr_scene_blur_from_node(node);
        woodland_json_obj_int(&obj, "w", blur->width);
        woodland_json_obj_int(&obj, "h", blur->height);
        woodland_json_obj_bool(&obj, "optimized", blur->should_only_blur_bottom_layer);
        int corners[4] = {blur->corners.top_left, blur->corners.top_right,
                          blur->corners.bottom_right, blur->corners.bottom_left};
        woodland_json_obj_key(&obj, "corners");
        woodland_json_int_array(out, corners, 4);
    }
    else if (node->type == WLR_SCENE_NODE_OPTIMIZED_BLUR) {
        struct wlr_scene_optimized_blur *opt = wlr_scene_optimized_blur_from_node(node);
        woodland_json_obj_int(&obj, "w", opt->width);
        woodland_json_obj_int(&obj, "h", opt->height);
    }
    else if (node->type == WLR_SCENE_NODE_SHADOW) {
        struct wlr_scene_shadow *shadow = wlr_scene_shadow_from_node(node);
        woodland_json_obj_int(&obj, "w", shadow->width);
        woodland_json_obj_int(&obj, "h", shadow->height);
        woodland_json_obj_int(&obj, "corner_radius", shadow->corner_radius);
        woodland_json_obj_int(&obj, "blur_sigma", (int)(shadow->blur_sigma + 0.5f));
        int rgba[4];
        for (int i = 0; i < 4; i++) {
            rgba[i] = (int)(shadow->color[i] * 255.0f + 0.5f);
        }
        woodland_json_obj_key(&obj, "rgba");
        woodland_json_int_array(out, rgba, 4);
    }
#endif

    if (node->type == WLR_SCENE_NODE_TREE && depth < ctx->max_depth) {
        struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
        woodland_json_obj_key(&obj, "children");
        struct woodland_json_arr arr;
        woodland_json_arr_open(&arr, out);
        struct wlr_scene_node *child;
        wl_list_for_each(child, &tree->children, link)
        {
            if (ctx->nodes >= ctx->max_nodes) {
                break;
            }
            woodland_json_arr_sep(&arr);
            dump_node(ctx, child, depth + 1);
        }
        woodland_json_arr_close(&arr);
        if (ctx->nodes >= ctx->max_nodes) {
            woodland_json_obj_bool(&obj, "truncated", true);
        }
    } else if (node->type == WLR_SCENE_NODE_TREE &&
               !wl_list_empty(&wlr_scene_tree_from_node(node)->children)) {
        /* 深度截断也要标出来，否则调用方会把“没导出”误当成“不存在” */
        woodland_json_obj_bool(&obj, "truncated", true);
    }
    woodland_json_obj_close(&obj);
}

static void ipc_dump_scene(struct woodland_server *server, struct woodland_json *out)
{
    /* first=false：ok/cmd 前缀已手写 */
    struct woodland_json_obj obj = {.json = out, .first = false};
    woodland_json_raw(out, "{\"ok\":true,\"cmd\":\"dump_scene\"");
    if (!server->scene) {
        woodland_json_obj_str(&obj, "error", "no scene");
        woodland_json_obj_close(&obj);
        return;
    }
    woodland_json_obj_key(&obj, "tree");
    struct scene_dump_ctx ctx = {
        .out = out,
        .nodes = 0,
        .max_nodes = SCENE_MAX_NODES,
        .max_depth = SCENE_MAX_DEPTH,
    };
    dump_node(&ctx, &server->scene->tree.node, 0);
    woodland_json_obj_int(&obj, "nodes", ctx.nodes);
    woodland_json_obj_close(&obj);
}

static void ipc_get_config(struct woodland_server *server, struct woodland_json *out)
{
    struct woodland_json_obj obj = {.json = out, .first = false};
    woodland_json_raw(out, "{\"ok\":true,\"cmd\":\"get_config\"");
    woodland_json_obj_key(&obj, "config");
    if (server->config) {
        woodland_config_dump_json(server->config, out);
    } else {
        woodland_json_raw(out, "null");
    }
    woodland_json_obj_close(&obj);
}

static bool ipc_cmd_get_shortcuts(struct woodland_server *server, const char *args,
                                  struct woodland_json *out)
{
    (void)args;
    struct woodland_json_obj obj = {.json = out, .first = false};
    woodland_json_raw(out, "{\"ok\":true,\"cmd\":\"get_shortcuts\"");
    woodland_json_obj_key(&obj, "shortcut_manager");
    woodland_protocol_shortcut_status(server, out);
    woodland_json_obj_close(&obj);
    return true;
}

static void ipc_config_file_entry(struct woodland_json_obj *parent, const char *key,
                                  bool (*path_fn)(char *buf, size_t size))
{
    char path[PATH_MAX];
    bool have = path_fn(path, sizeof(path));
    struct woodland_json_obj obj;
    woodland_json_obj_key(parent, key);
    woodland_json_obj_open(&obj, parent->json);
    woodland_json_obj_str(&obj, "path", have ? path : NULL);
    woodland_json_obj_bool(&obj, "exists", have && access(path, R_OK) == 0);
    woodland_json_obj_close(&obj);
}

static bool ipc_cmd_get_config_files(struct woodland_server *server, const char *args,
                                     struct woodland_json *out)
{
    (void)args;
    char *search = woodland_config_resolve_path(NULL);

    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_bool(&obj, "ok", true);
    woodland_json_obj_str(&obj, "cmd", "get_config_files");

    woodland_json_obj_key(&obj, "config_toml");
    struct woodland_json_obj toml;
    woodland_json_obj_open(&toml, out);
    woodland_json_obj_str(&toml, "resolved_path", search);
    woodland_json_obj_str(&toml, "loaded_path",
                          server->config ? server->config->loaded_path : NULL);
    woodland_json_obj_bool(&toml, "exists", search && access(search, R_OK) == 0);
    woodland_json_obj_close(&toml);
    free(search);

    ipc_config_file_entry(&obj, "appearance_json", woodland_config_appearance_path);
    ipc_config_file_entry(&obj, "outputs_json", woodland_output_config_json_path);
    ipc_config_file_entry(&obj, "output_uuids_json", woodland_output_config_uuids_path);

    woodland_json_obj_key(&obj, "shortcut_client");
    struct woodland_json_obj sc;
    woodland_json_obj_open(&sc, out);
    woodland_json_obj_str(&sc, "env", getenv("WOODLAND_SHORTCUTD"));
    woodland_json_obj_close(&sc);

    woodland_json_obj_close(&obj);
    return true;
}

static bool ipc_cmd_config_schema(struct woodland_server *server, const char *args,
                                  struct woodland_json *out)
{
    (void)server;
    (void)args;
    woodland_json_raw(out, "{\"ok\":true,\"cmd\":\"config_schema\",\"schema\":");
    woodland_json_raw(out, woodland_ipc_config_schema_json);
    woodland_json_raw(out, "}");
    return true;
}

static bool ipc_reload_config(struct woodland_server *server, struct woodland_json *out)
{
    /*
     * reload 会改动在线设备：[[output]] 的缩放、[input.touchpad] 都只在设备
     * 接入时读过一次，重载后要重新落到设备上。这与 move/focus 同属写操作，
     * 按 src/ipc/AGENTS.md 的“默认只读”约束必须由 --debug-ctl 开放。
     */
    if (!server->debug_ctl) {
        struct woodland_json_obj deny;
        woodland_json_obj_open(&deny, out);
        woodland_json_obj_bool(&deny, "ok", false);
        woodland_json_obj_str(&deny, "cmd", "reload_config");
        woodland_json_obj_bool(&deny, "reloaded", false);
        woodland_json_obj_str(&deny, "error",
                              "write commands disabled: start woodland with --debug-ctl");
        woodland_json_obj_close(&deny);
        return false;
    }

    bool ok = woodland_config_reload(server);
    /*
     * 与 SIGHUP 走同一个后置步骤：[[output]] 的缩放、[input.touchpad] 都
     * 只在设备接入时读过一次。之前这里只调 woodland_config_reload，导致
     * wctl reload 回报 ok:true 但在线触摸板/输出一个都没刷新。
     */
    if (ok && server->hooks.config && server->hooks.config->apply_side_effects) {
        server->hooks.config->apply_side_effects(server);
    }
    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_bool(&obj, "ok", ok);
    woodland_json_obj_str(&obj, "cmd", "reload_config");
    woodland_json_obj_bool(&obj, "reloaded", ok);
    woodland_json_obj_str(&obj, "path", server->config ? server->config->loaded_path : NULL);
    woodland_json_obj_close(&obj);
    return ok;
}

/* ==================== 分发 ==================== */

/* help 的输出从 ipc_commands 生成：表是唯一事实源，不会和实现漂移 */
static void ipc_help(const struct woodland_server *server, struct woodland_json *out)
{
    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_bool(&obj, "ok", true);
    woodland_json_obj_str(&obj, "cmd", "help");
    woodland_json_obj_int(&obj, "schema_version", WOODLAND_IPC_SCHEMA_VERSION);

    woodland_json_obj_key(&obj, "commands");
    struct woodland_json_arr cmds;
    woodland_json_arr_open(&cmds, out);
    for (size_t i = 0; i < sizeof(ipc_commands) / sizeof(ipc_commands[0]); i++) {
        const struct ipc_command *doc = &ipc_commands[i];
        woodland_json_arr_sep(&cmds);

        struct woodland_json_obj cmd_obj;
        woodland_json_obj_open(&cmd_obj, out);
        woodland_json_obj_str(&cmd_obj, "name", doc->names[0]);
        woodland_json_obj_str(&cmd_obj, "desc", doc->desc);

        woodland_json_obj_key(&cmd_obj, "fields");
        struct woodland_json_arr fields;
        woodland_json_arr_open(&fields, out);
        for (size_t f = 0; f < doc->nfields; f++) {
            woodland_json_arr_sep(&fields);
            struct woodland_json_obj field;
            woodland_json_obj_open(&field, out);
            woodland_json_obj_str(&field, "name", doc->fields[f].name);
            woodland_json_obj_str(&field, "type", doc->fields[f].type);
            woodland_json_obj_str(&field, "desc", doc->fields[f].desc);
            woodland_json_obj_close(&field);
        }
        woodland_json_arr_close(&fields);
        woodland_json_obj_close(&cmd_obj);
    }
    woodland_ipc_ctl_help(server, out, &cmds);
    woodland_json_arr_close(&cmds);
    woodland_json_obj_close(&obj);
}

static void respond_error(struct woodland_json *out, const char *cmd, const char *message)
{
    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_bool(&obj, "ok", false);
    woodland_json_obj_str(&obj, "cmd", cmd);
    woodland_json_obj_str(&obj, "error", message);
    woodland_json_obj_close(&obj);
}

/* ==================== 命令 handler ==================== */

static bool ipc_cmd_help(struct woodland_server *server, const char *args,
                         struct woodland_json *out)
{
    (void)args;
    ipc_help(server, out);
    return true;
}

static bool ipc_cmd_ping(struct woodland_server *server, const char *args,
                         struct woodland_json *out)
{
    (void)args;
    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_bool(&obj, "ok", true);
    woodland_json_obj_str(&obj, "cmd", "ping");
    woodland_json_obj_int(&obj, "pid", (long long)getpid());
    woodland_json_obj_int(&obj, "renderer_recoveries",
                          (long long)server->renderer_recoveries);
    woodland_json_obj_close(&obj);
    return true;
}

static bool ipc_cmd_magnifier(struct woodland_server *server, const char *args,
                              struct woodland_json *out)
{
    (void)args;
    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_bool(&obj, "ok", true);
    woodland_json_obj_str(&obj, "cmd", "magnifier");
    woodland_json_obj_bool(&obj, "active", woodland_magnifier_active(server));
    woodland_json_obj_key(&obj, "zoom");
    woodland_json_fmt(out, "%.3f", woodland_magnifier_current_zoom(server));
    woodland_json_obj_key(&obj, "target");
    woodland_json_fmt(out, "%.3f", woodland_magnifier_target_zoom(server));
    woodland_json_obj_int(&obj, "step", woodland_magnifier_step(server));
    woodland_json_obj_bool(&obj, "animate", woodland_magnifier_animate(server));
    woodland_json_obj_close(&obj);
    return true;
}

static bool ipc_cmd_get_tree(struct woodland_server *server, const char *args,
                             struct woodland_json *out)
{
    (void)args;
    ipc_get_tree(server, out);
    return true;
}

static bool ipc_cmd_get_focus(struct woodland_server *server, const char *args,
                              struct woodland_json *out)
{
    (void)args;
    ipc_get_focus(server, out);
    return true;
}

static bool ipc_cmd_get_trace(struct woodland_server *server, const char *args,
                              struct woodland_json *out)
{
    (void)server;
    (void)args;
    /* 未开 --trace 时也回 200：是一份 enabled=false 的完整响应，
     * 脚本不用为"有没有开"分叉 */
    woodland_trace_dump(out);
    return true;
}

static bool ipc_cmd_get_listeners(struct woodland_server *server, const char *args,
                                  struct woodland_json *out)
{
    (void)server;
    (void)args;
    /* 注册序号即调用顺序：一眼看出漏注册/顺序反了 */
    woodland_listener_dump(out);
    return true;
}

static bool ipc_cmd_dump_scene(struct woodland_server *server, const char *args,
                               struct woodland_json *out)
{
    (void)args;
    ipc_dump_scene(server, out);
    return true;
}

static bool ipc_cmd_self_check(struct woodland_server *server, const char *args,
                               struct woodland_json *out)
{
    (void)args;
    /* selfcheck_run 用 first=false 接着这个写了一半的对象继续 */
    woodland_json_raw(out, "{\"cmd\":\"self_check\"");
    int failures = woodland_selfcheck_run(server, out);
    woodland_json_raw(out, "}");
    return failures == 0;
}

static bool ipc_cmd_get_config(struct woodland_server *server, const char *args,
                               struct woodland_json *out)
{
    (void)args;
    ipc_get_config(server, out);
    return true;
}

static bool ipc_cmd_reload_config(struct woodland_server *server, const char *args,
                                  struct woodland_json *out)
{
    (void)args;
    return ipc_reload_config(server, out);
}

static bool ipc_cmd_pixel(struct woodland_server *server, const char *args,
                          struct woodland_json *out)
{
    return woodland_ipc_cmd_pixel(server, args, out);
}

static bool ipc_cmd_screenshot(struct woodland_server *server, const char *args,
                               struct woodland_json *out)
{
    return woodland_ipc_cmd_screenshot(server, args, out);
}

static bool ipc_cmd_wait(struct woodland_server *server, const char *args,
                         struct woodland_json *out)
{
    return woodland_ipc_cmd_wait_sync(server, args, out);
}

static bool dispatch(struct woodland_server *server, const char *line, struct woodland_json *out)
{
    /* 取第一个空白分隔的词作为命令名 */
    const char *p = line;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    char cmd[32];
    size_t n = 0;
    while (p[n] && p[n] != ' ' && p[n] != '\t' && n + 1 < sizeof(cmd)) {
        cmd[n] = p[n];
        n++;
    }
    cmd[n] = '\0';

    if (cmd[0] == '\0') {
        respond_error(out, "", "empty command");
        return false;
    }
    {
        bool ctl_ok = false;
        if (woodland_ipc_ctl_dispatch(server, cmd, p + n, out, &ctl_ok)) {
            return ctl_ok;
        }
    }
    for (size_t i = 0; i < sizeof(ipc_commands) / sizeof(ipc_commands[0]); i++) {
        const struct ipc_command *command = &ipc_commands[i];
        for (const char *const *name = command->names; *name; name++) {
            if (strcmp(cmd, *name) == 0) {
                return command->handler(server, p + n, out);
            }
        }
    }

    respond_error(out, cmd, "unknown command, try 'help'");
    return false;
}

/*
 * 对外契约比内部实现多一条：**只要 out 交了回来，里面一定是一段完整的
 * JSON**。拼装中途 OOM 时，缓冲区里是半截对象，传输层拿它当响应发出去
 * 会让客户端解析失败；把它在这里换成一整条错误响应，调用方就不用知道
 * 内存失败这回事——那本来就是查询层的问题。
 */
bool woodland_ipc_dispatch(struct woodland_server *server, const char *line,
                           struct woodland_json *out)
{
    if (!server || !line || !out) {
        return false;
    }
    bool ok = dispatch(server, line, out);
    if (!woodland_json_ok(out)) {
        woodland_json_finish(out);
        woodland_json_init(out);
        respond_error(out, "", "out of memory");
        return false;
    }
    return ok;
}
