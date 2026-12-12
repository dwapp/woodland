// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口规则应用器（shell 侧）。
 *
 * 分工：
 *   src/rules/     纯计算（匹配 + 合并），零依赖，可单独单测
 *   本文件         把策略快照翻译成窗口写入口的调用
 *
 * 之所以要单独一个头文件而不是塞进 shell_internal.h：ipc 层要能问
 * "这条规则为什么没生效"（wctl rules explain），而它不该被拖进
 * shell 内部的其他符号里。
 */
#ifndef WOODLAND_RULE_APPLY_H
#define WOODLAND_RULE_APPLY_H

#include <stdbool.h>

#include "window_rules.h"

struct woodland_view;

/** 填充规则匹配用的只读快照（floating 取布局判据，见实现注释）。 */
void woodland_rule_info_from_view(struct woodland_rule_view_info *info,
                                  const struct woodland_view *view);

/**
 * 对单个视图求值并把结果应用到窗口状态。
 *
 * 调用时机（INITIAL 模型，只在这些点）：
 *   1. woodland_view_map()：place_initial 之前；
 *   2. app_id / title / tag / class 变化后（覆盖 X11 元数据晚到的情形）；
 *   3. 配置 reload（P1）。
 *
 * 幂等：policy 没有变化的属性不会再触发 configure。
 */
void woodland_rule_evaluate_view(struct woodland_view *view);

/**
 * 晚到事件（tag / WM_CLASS 变化）后的统一重求值入口。
 *
 * 未映射：只更新 policy，不 apply、不重排（first_map 会再求值）。
 * 已映射：求值并 apply，随后收敛焦点（持焦窗口变得不可聚焦时回落）与布局。
 */
void woodland_view_rules_reeval(struct woodland_view *view);

/**
 * 把已算好的 policy 应用到窗口。prev 是求值前的快照（用于判断"哪些属性
 * 变了"）；传 NULL 表示全部按当前 policy 应用。
 */
void woodland_rule_apply_view(struct woodland_view *view,
                              const struct woodland_view_policy *prev);

#endif /* WOODLAND_RULE_APPLY_H */
