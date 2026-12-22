// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_OUTPUT_H
#define WOODLAND_OUTPUT_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include "scene.h"

struct woodland_server;
struct wlr_scene_optimized_blur;

struct woodland_output {
    struct wl_list link;               // woodland_server.outputs
    struct woodland_server *server;
    uint64_t id_bit;                   // 输出唯一位标识（1ULL << n，用于视图输出缓存闸门）
    struct wlr_output *wlr_output;
    struct wlr_scene_output *scene_output;
    struct wlr_scene_tree *layer_tree[4]; // 下标 = zwlr_layer_shell_v1_layer 枚举
    struct wlr_scene_optimized_blur *optimized_blur; // background 层之上的预模糊缓存节点
    struct wlr_box usable_area;        // 扣除 exclusive zone 后的可用区域
    bool usable_area_valid;            // usable_area 是否已被 arrange 初始化
    bool destroying;                   // 输出正在销毁，跳过对窗口的副作用同步
    /*
     * 上一次 commit 时的缩放与逻辑分辨率（mode/transform 均会反映到有效分辨率）。
     *
     * `wlr_output->scale` 与分辨率有三条改动路径（backend 的 request_state、
     * output-management 的 apply、配置重载），只有第一条会发 request_state，
     * 但三条都会以一次成功的 commit 收尾，所以相关重刷挂在 commit 上、
     * 用这三个字段当闸门——commit 每帧都发，不比对就等于每帧重排全部 SSD 与工作区。
     */
    float last_scale;
    int last_eff_width;
    int last_eff_height;
    /* 上一次 commit 的 enabled 状态，翻转时通知 workspace 重算组绑定。 */
    bool last_enabled;
    struct wl_listener frame;
    struct wl_listener request_state;
    struct wl_listener commit;
    struct wl_listener destroy;
    /*
     * treeland-output-uuid 的稳定标识（36 字节小写连字符格式 + NUL）。
     * 接入时由 output-uuids.json 恢复或现生成并立即落盘，物理设备
     * 生命周期内不变。协议层只读这个字段，不持有输出指针。
     */
    char uuid[37];
};

bool woodland_output_init(struct woodland_server *server);
void woodland_output_finish(struct woodland_server *server);

/*
 * GPU reset 恢复时把全部输出（含禁用中的）重绑到新的
 * allocator/renderer。任一输出失败即返回 false，此时已重绑的输出
 * 停在新的一对上，调用方负责用旧的一对再调一次回滚。
 */
bool woodland_output_reinit_render(struct woodland_server *server,
                                   struct wlr_allocator *allocator,
                                   struct wlr_renderer *renderer);

/**
 * 把配置里 [[output]] 的 scale 应用到已存在的输出。
 *
 * 只消费 scale：position / enabled 仍不消费（既有缺口，不是这里漏了）。
 * 只在配置重载之后调用——`woodland_config_apply()` 也会被
 * treeland-appearance 的 set_* 触发，在那里重放配置值会把用户刚用
 * wlr-randr 调的缩放打回去。缩放相关的刷新由 output 的 commit 监听器
 * 统一负责（`output.c` 里的 woodland_output_refresh_all()），这里只管提交。
 */
void woodland_output_apply_rules(struct woodland_server *server);

/** 判定给定输出当前是否允许异步页面翻转（撕裂） */
bool woodland_output_get_tearing_allowance(struct woodland_output *output);

/** 渲染并提交输出（包含撕裂判定与回退） */
bool woodland_output_commit(struct woodland_output *output);

/** 按 treeland-output-uuid 的 uuid 查已连接输出；未找到返回 NULL。 */
struct woodland_output *woodland_output_by_uuid(struct woodland_server *server,
                                                const char *uuid);

/**
 * 为新接入输出赋 uuid：优先恢复 output-uuids.json 中已存值（格式合法
 * 才用），否则生成随机 v4 uuid 并合并落盘。返回 true 表示本次新生成。
 * 调用方应在输出入链后、广播 wl_output 前调用。
 */
bool woodland_output_uuid_assign(struct woodland_output *output);

#endif
