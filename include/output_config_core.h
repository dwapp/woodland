// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_OUTPUT_CONFIG_CORE_H
#define WOODLAND_OUTPUT_CONFIG_CORE_H

/*
 * 输出配置的纯数据层：outputs.json / output-uuids.json 的解析、合并、格式校验。
 *
 * 与 rules_lib / geometry_lib 同一模式：这里只吃字符串和数据结构，不碰文件系统、
 * wlr_output、server，所以单测喂一段 JSON 文本就能断言结果。读写文件、从 wlr_output
 * 取标识、把配置应用到输出，都留在 src/output/output_config.c。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wayland-server-protocol.h>

struct woodland_saved_output {
    char *name;
    char *output_id; /* 物理设备标识 (model:serial)，无 EDID 时为 NULL */
    bool enabled;
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    int32_t refresh; /* 毫赫兹 (mHz)，例如 60000 代表 60Hz */
    double scale;
    enum wl_output_transform transform;
    bool adaptive_sync;
};

struct woodland_saved_outputs {
    struct woodland_saved_output *items;
    size_t count;
};

/* 配置文件大小上限：超过按损坏处理，调用方读文件时用它 */
#define WOODLAND_OUTPUTS_CONFIG_MAX (1024u * 1024u)

/**
 * 解析 outputs.json 文本（NUL 结尾）。顶层不是数组返回 false；坏条目只跳过它自己，
 * 后面的合法条目照常保留。失败时 list 为空（已清零），成功后用 finish 释放。
 */
bool woodland_saved_outputs_parse(const char *text, struct woodland_saved_outputs *list);

void woodland_saved_outputs_finish(struct woodland_saved_outputs *list);

const struct woodland_saved_output *
woodland_saved_outputs_find_by_name(const struct woodland_saved_outputs *list, const char *name);

/**
 * 按物理标识优先、名字兜底查找（woodland_saved_outputs_find 的纯数据半边）。
 * output_id 可为 NULL（无 EDID 的输出只能按名字找）。
 */
const struct woodland_saved_output *
woodland_saved_outputs_find_by_identity(const struct woodland_saved_outputs *list,
                                        const char *output_id, const char *name);

/**
 * 把 entry 合并进 list：output_id 或 name 命中则替换（preserve_position 时保留旧坐标），
 * 否则追加。字符串深拷贝，entry 仍归调用方。
 */
void woodland_saved_outputs_upsert(struct woodland_saved_outputs *list,
                                   const struct woodland_saved_output *entry,
                                   bool preserve_position);

/* ---------- output uuid 注册表 ---------- */

struct woodland_uuid_entry {
    char *id;
    char *uuid;
    int fmt; /* 键编码版本：2 = 带种类标签的现行编码；缺失/其他 = 旧编码 */
};

struct woodland_uuid_list {
    struct woodland_uuid_entry *items;
    size_t count;
};

/** 36 字节小写 8-4-4-4-12 十六进制（treeland-output-uuid 要求）。 */
bool woodland_uuid_format_valid(const char *uuid);

/** 键里的 % : @ # 转成 %XX，保证各段之间的分隔符无歧义。 */
void woodland_uuid_key_escape(const char *in, char *out, size_t size);

bool woodland_uuid_list_parse(const char *text, struct woodland_uuid_list *list);
void woodland_uuid_list_finish(struct woodland_uuid_list *list);

#endif /* WOODLAND_OUTPUT_CONFIG_CORE_H */
