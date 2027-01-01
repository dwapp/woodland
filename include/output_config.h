// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_OUTPUT_CONFIG_H
#define WOODLAND_OUTPUT_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>

#include "output_config_core.h"

struct woodland_server;
struct woodland_output;

bool woodland_saved_outputs_load(struct woodland_saved_outputs *list);

/** outputs.json / output-uuids.json 的实际路径（~/.config/woodland/ 下）。 */
bool woodland_output_config_json_path(char *buf, size_t size);
bool woodland_output_config_uuids_path(char *buf, size_t size);

/** 在配置列表中按 wlr_output 查找记录（优先匹配物理 output_id，再退回 name） */
const struct woodland_saved_output *
woodland_saved_outputs_find(const struct woodland_saved_outputs *list,
                            const struct wlr_output *wlr);

/**
 * 将 server 中当前所有活动输出的状态持久化到 $XDG_CONFIG_HOME/woodland/outputs.json。
 * 采取合并更新策略：当前在线的输出更新其最新参数，离线输出的历史配置予以保留。
 * 当仅有单块输出在线时，保留其原有的历史坐标（preservePosition），避免临时居中冲掉多屏拼接布局。
 */
void woodland_output_config_save(struct woodland_server *server);

/**
 * 新输出接入时，尝试根据已保存的 outputs.json 配置其模式、缩放、变换与布局位置。
 * 返回 true 表示命中了持久化配置并已应用；返回 false 表示未命中。
 */
bool woodland_output_config_restore(struct woodland_output *output,
                                    struct wlr_output_state *state,
                                    int32_t *out_x, int32_t *out_y);

#endif
