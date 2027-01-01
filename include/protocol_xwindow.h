// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PROTOCOL_XWINDOW_H
#define WOODLAND_PROTOCOL_XWINDOW_H

#include <stdbool.h>
#include <stdint.h>

struct woodland_server;
struct woodland_json;

/* ==================== treeland-xwindow-control-v1 ==================== */

/*
 * 每条 set_xwindow_position_relative 的处置结果。名字是稳定字符串，冒烟脚本
 * 按它断言；档位与协议族实现共用这一份枚举，别在两处各写一遍。
 */
enum woodland_xwindow_outcome {
    WOODLAND_XWINDOW_NONE = 0,       /* 还没有收到过请求 */
    WOODLAND_XWINDOW_MOVED,          /* 找到窗口并摆好，callback.done(0) */
    WOODLAND_XWINDOW_NO_XWAYLAND,    /* 运行期 Xwayland 层没建起来 */
    WOODLAND_XWINDOW_INVALID_ANCHOR, /* anchor 不属于本 client / 不在场景里 */
    WOODLAND_XWINDOW_NO_WINDOW,      /* wid 找不到，或窗口尚未映射 */
    WOODLAND_XWINDOW_OUT_OF_RANGE,   /* 目标超出 X11 int16 坐标，不能截断后假装成功 */
    WOODLAND_XWINDOW_CALLBACK_FAILED,/* 连 wl_callback 都分配不出来 */
};

/*
 * 权限边界（P2-4）：woodland 没有 DDE 的 app_id / 签名授权服务。用户 socket
 * 本身只接受同 uid 连接，所以唯一要挡的是带 security context 的沙箱连接；
 * "非沙箱"不等于上游要求的 target 与 anchor 同 session 的隔离——任何本 session
 * 的非沙箱进程都能按 X11 window id 挪动别人的窗口。这是当前权限模型的真实
 * 边界，别把 bind 校验误读成已等价实现 DDE 特权授权。
 */

/** 稳定字符串（unknown 值返回 "unknown"）。 */
const char *woodland_xwindow_outcome_name(enum woodland_xwindow_outcome outcome);

/*
 * dx/dy 是协议的 wl_fixed_t（24.8 定点，typedef int32_t）。这里用 int32_t
 * 收口，公开头就不必为了两个纯函数引入 wayland 头。
 * 取整按"四舍五入、远离 0"，和 treeland 用 double 平移后交给场景的观感一致。
 */
int woodland_xwindow_control_round_fixed(int32_t value);

/**
 * 目标位置 = anchor 左上角 + 取整后的偏移。
 *
 * 64 位中间量 + int32 饱和：anchor 本身来自场景布局，客户端却能通过 fixed
 * 传入很大的偏移，直接 int 相加会 UB。饱和后的值只用于诊断/记账，真正落到
 * X11 之前必须过 woodland_xwindow_target_in_x11_range()。纯函数，单测直接调。
 */
void woodland_xwindow_control_target(int anchor_x, int anchor_y,
                                     int32_t dx, int32_t dy,
                                     int *out_x, int *out_y);

/**
 * X11 的 wlr_xwayland_surface_configure() 收 int16_t x/y；超范围时强转会把
 * 窗口配到完全不同的坐标，随后 X server 回 ConfigureNotify 又会把 scene 节点
 * 拉回去，两份真相同时错。调用摆位钩子前先验一次，越界直接回 done(1)。
 */
bool woodland_xwindow_target_in_x11_range(int x, int y);

/** 全局诊断（bind 数、累计/成败计数、最近一次请求怎么处置）写进 get_tree。 */
void woodland_protocol_xwindow_control_status(struct woodland_server *server,
                                              struct woodland_json *out);

#endif
