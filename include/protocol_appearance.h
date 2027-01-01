// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PROTOCOL_APPEARANCE_H
#define WOODLAND_PROTOCOL_APPEARANCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct woodland_server;
struct woodland_json;

/* ==================== treeland-appearance / -manager ==================== */

/*
 * set_* 请求的处置分档。
 *
 * 表和实现放在一起（src/protocol/appearance.c），这里是它的公开视图：wctl 的
 * recorded_only 列表和单元测试都从这张表生成，避免"改了一个请求的档位、
 * 忘了同步文档/测试"。
 */
enum woodland_appearance_effect {
    WOODLAND_APPEARANCE_APPLIED = 0, /* 有渲染消费方，客户端能看到变化 */
    WOODLAND_APPEARANCE_RECORDED,    /* 只记录：woodland 还没有消费方 */
};

struct woodland_appearance_setting {
    const char *request;  /* 协议请求名，如 "set_cursor_theme" */
    enum woodland_appearance_effect effect;
    const char *consumer; /* 谁消费它；RECORDED 时恒为 NULL */
};

/** 全部 set_* 的分档表（11 项）。count 出参可为 NULL。 */
const struct woodland_appearance_setting *woodland_appearance_settings(size_t *count);

/** 按请求名查分档；未知返回 NULL。 */
const struct woodland_appearance_setting *woodland_appearance_setting_find(const char *request);

/*
 * 越界裁剪：协议要求把 0 / 超大值收到"合成器支持的范围"，而不是回一个错误
 * （两张 XML 都没有错误枚举）。纯函数，单测直接调，不必起合成器。
 */
uint32_t woodland_appearance_clamp_cursor_size(uint32_t value);
uint32_t woodland_appearance_clamp_titlebar_height(uint32_t value); /* 0 合法 = 隐藏 */
uint32_t woodland_appearance_clamp_corner_radius(uint32_t value);
uint32_t woodland_appearance_clamp_font_size(uint32_t value); /* points * 10 */

/** 外观状态（观测者/管理者数量、当前值、最近一次处置）写进 get_tree。 */
void woodland_protocol_appearance_status(struct woodland_server *server,
                                         struct woodland_json *out);

/**
 * 配置热重载之后把当前外观全量重播给观测端。
 *
 * 重载会把协议写进 config 的运行期值重置回文件值，订阅 treeland-appearance
 * 的客户端必须收到变化；否则控制中心显示的还是它刚设的深色，而合成器已经
 * 回到文件里的浅色。
 */
void woodland_protocol_refresh_appearance(struct woodland_server *server);

#endif
