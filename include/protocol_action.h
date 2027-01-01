// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PROTOCOL_ACTION_H
#define WOODLAND_PROTOCOL_ACTION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct woodland_server;
struct woodland_workspace;
struct wlr_keyboard;
struct wlr_keyboard_key_event;
struct woodland_json;

/* ==================== treeland-compositor-action ==================== */

/*
 * 前三个是纯函数（不碰 display、不连客户端）：动作表、工作区名、相邻
 * 工作区都能在栈上验证，不必为了测它们起一个合成器；最后一个是只读
 * getter。协议实现与单元测试共用同一份推导，免得测试自己抄一遍 1..12
 * 的映射。
 */
enum woodland_protocol_action_class {
    WOODLAND_PROTO_ACTION_INVALID,       /* 枚举之外的值（0、>30） */
    WOODLAND_PROTO_ACTION_WORKSPACE,    /* workspace_1..12 */
    WOODLAND_PROTO_ACTION_WORKSPACE_PREV,
    WOODLAND_PROTO_ACTION_WORKSPACE_NEXT,
    WOODLAND_PROTO_ACTION_MULTITASK,    /* open/close/toggle_multitask_view (16..18) */
    WOODLAND_PROTO_ACTION_SHOW_DESKTOP, /* show_desktop (15) */
    WOODLAND_PROTO_ACTION_ZOOM,         /* zoom_in/out/reset (19..21) */
    WOODLAND_PROTO_ACTION_UNSUPPORTED,  /* 22..30：woodland 暂无对应状态机 */
};

enum woodland_protocol_action_class
woodland_protocol_action_classify(uint32_t action);

/** workspace_N -> 名字 "1".."12"；其它动作或缓冲不足返回 false。 */
bool woodland_protocol_action_workspace_name(uint32_t action, char *buf, size_t len);

/**
 * 当前工作区在 server->workspaces 上的前/后一个；边界不绕回（没有上一个
 * 就属于"不能执行"，协议要求忽略）。server 可以是栈上只填了 workspaces
 * 链表的假结构。
 */
struct woodland_workspace *woodland_protocol_action_adjacent_workspace(
    struct woodland_server *server, bool next);

/**
 * 最近一次 trigger 的处置结果，给 wctl get_tree 用。出参都可为 NULL；
 * 协议层没建起来时 available=false、计数为 0、last_outcome=NULL。
 */
void woodland_protocol_compositor_action_status(struct woodland_server *server,
                                                bool *available,
                                                uint32_t *trigger_count,
                                                uint32_t *last_action,
                                                const char **last_outcome);

/* ==================== treeland-shortcut-manager-v3 ==================== */

/*
 * 下面这组是不依赖 display / wlroots 的纯函数：QKeySequence PortableText
 * 的解析、匹配与动作分类都能在栈上验证，单元测试不必起合成器。协议实现
 * 与测试共用同一份推导，避免各自抄一遍 0..45 的动作表。
 */
enum woodland_shortcut_mod {
    WOODLAND_SC_MOD_CTRL  = 1u << 0,
    WOODLAND_SC_MOD_ALT   = 1u << 1,
    WOODLAND_SC_MOD_SHIFT = 1u << 2,
    WOODLAND_SC_MOD_META  = 1u << 3,
};

struct woodland_shortcut_key {
    uint32_t mods;     /* enum woodland_shortcut_mod 的位或 */
    uint32_t sym;      /* xkb_keysym_t（uint32_t）；主键，不含修饰键 */
    char text[64];     /* 规范化后的 PortableText，如 "Ctrl+Alt+Delete" */
};

enum woodland_shortcut_parse_result {
    WOODLAND_SC_PARSE_OK = 0,
    WOODLAND_SC_PARSE_EMPTY,
    WOODLAND_SC_PARSE_SEQUENCE,      /* 多段序列 "A, B"，协议只收单个组合 */
    WOODLAND_SC_PARSE_DUPLICATE_MOD,
    WOODLAND_SC_PARSE_BAD_TOKEN,
    WOODLAND_SC_PARSE_NO_KEY,
    WOODLAND_SC_PARSE_TOO_LONG,
};

enum woodland_shortcut_parse_result
woodland_shortcut_key_parse(const char *text, struct woodland_shortcut_key *out);

/** 稳定字符串（冒烟脚本按名字断言）；未知结果返回 "unknown"。 */
const char *woodland_shortcut_parse_name(enum woodland_shortcut_parse_result result);

/** 把 (mods, sym) 格式化成 PortableText；缓冲不足返回 false。 */
bool woodland_shortcut_key_format(uint32_t mods, uint32_t sym, char *buf, size_t len);

/** capture_next_shortcut 协议里定义的「有效快捷键」判定。 */
bool woodland_shortcut_key_is_valid(uint32_t mods, uint32_t sym);

/** 绑定与按键事件是否同一个组合（sym 按大小写不敏感比较）。 */
bool woodland_shortcut_key_matches(const struct woodland_shortcut_key *key,
                                    uint32_t mods, uint32_t sym);

enum woodland_shortcut_action_class {
    WOODLAND_SC_ACTION_INVALID,
    WOODLAND_SC_ACTION_NOTIFY,
    WOODLAND_SC_ACTION_WORKSPACE,
    WOODLAND_SC_ACTION_WORKSPACE_PREV,
    WOODLAND_SC_ACTION_WORKSPACE_NEXT,
    WOODLAND_SC_ACTION_VIEW,          /* 最大化/最小化/关闭/移动/缩放 */
    WOODLAND_SC_ACTION_MOVE_WORKSPACE,
    WOODLAND_SC_ACTION_MULTITASK,     /* open/close/toggle_multitask_view (25..27) */
    WOODLAND_SC_ACTION_SHOW_DESKTOP,  /* show_desktop (24) */
    WOODLAND_SC_ACTION_TILE,
    WOODLAND_SC_ACTION_TASKSWITCH,    /* next/prev/sameapp_* (28..31) */
    WOODLAND_SC_ACTION_UNSUPPORTED,    /* woodland 暂无对应 shell 状态机 */
};

enum woodland_shortcut_action_class
woodland_shortcut_action_classify(uint32_t action);

struct wlr_keyboard;
struct wlr_keyboard_key_event;
struct woodland_json;

/**
 * 键盘事件先过 shortcut 族：返回 true 表示已被 capture 或某个绑定消费，
 * seat 不再把按键发给焦点 surface。
 *
 * 由 seat 的 keyboard_handle_key 在面板钩子之后调用；capture 的优先级高于
 * 注册绑定，符合协议「capture intercepts input with priority over
 * registered shortcut bindings」。
 *
 * binding_hit 非 NULL 时写回"这次消费来自某个已注册绑定"（capture 与
 * drain 窗口里的消费都写 false）。seat 用它决定要不要把这次 press 记进
 * 吞键位图——只有绑定命中的 press 才有必须一起吞掉的 release。
 */
bool woodland_protocol_shortcuts_key(struct woodland_server *server,
                                     struct wlr_keyboard *keyboard,
                                     const struct wlr_keyboard_key_event *event,
                                     bool *binding_hit);

/**
 * 指针 button / wheel 事件入口：有 pending capture 时按协议发
 * failed(interrupted) 并吞掉事件；否则返回 false，光标逻辑照常走。
 */
bool woodland_protocol_shortcuts_pointer(struct woodland_server *server);

/** 把 shortcut 族的只读状态写成一个完整 JSON 对象，给 wctl get_tree 用。 */
void woodland_protocol_shortcut_status(struct woodland_server *server,
                                       struct woodland_json *out);

#endif
