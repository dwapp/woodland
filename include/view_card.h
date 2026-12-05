// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_VIEW_CARD_H
#define WOODLAND_VIEW_CARD_H

#include <stdbool.h>

#include <wayland-server-core.h>
#include <wlr/util/box.h>

struct woodland_server;
struct woodland_view;
struct woodland_output;
struct wlr_scene_tree;

/*
 * 单个窗口的“预览卡片”：标题栏 + 图标 + 实时缩略图 + 关闭按钮 + 选中/悬停态。
 *
 * 多任务视图负责网格布局、选中/悬停/拖拽索引和工作区切换；卡片只负责自己
 * 的场景节点、缩略图采集与重绘。两边通过下面这组接口通信，卡片不依赖
 * `struct woodland_multitask_view`，因此 Alt+Tab、任务栏预览等后续用法可以
 * 直接复用它（当前只有多任务视图接入）。
 *
 * 卡片内的 surface 监听只负责标脏；什么时候刷新缩略图由持有者决定
 * （多任务视图用 30fps 节流定时器），通过 on_dirty 回调通知。
 */
struct woodland_view_card;

/**
 * 创建卡片并挂到 parent。
 *
 * box 是卡片外框（相对 parent）。output 只用于挑选缩略图的渲染格式，可为 NULL。
 * on_dirty 在卡片需要重新采集缩略图时调用（surface commit）；可为 NULL。
 * 失败返回 NULL。
 */
struct woodland_view_card *woodland_view_card_create(
    struct woodland_server *server, struct wlr_scene_tree *parent,
    struct woodland_view *view, const struct wlr_box *box, float scale,
    struct woodland_output *output,
    void (*on_dirty)(struct woodland_view_card *card, void *data), void *on_dirty_data);

/** 销毁卡片（含场景子树、缩略图监听与所有 buffer 引用）。 */
void woodland_view_card_destroy(struct woodland_view_card *card);

/** 卡片对应的窗口；卡片销毁后不再有效。 */
struct woodland_view *woodland_view_card_view(const struct woodland_view_card *card);

/** 卡片外框（与创建时传入的坐标系一致，是布局框而不是场景节点当前位置）。 */
void woodland_view_card_geometry(const struct woodland_view_card *card,
                                 struct wlr_box *out);

/** 关闭按钮热区（与 geometry 同坐标系；始终落在标题栏内）。 */
void woodland_view_card_close_box(const struct woodland_view_card *card,
                                  struct wlr_box *out);

/**
 * 命中区域。
 *
 * WOODLAND_VIEW_CARD_HIT_CLOSE 的热区落在标题栏内，两者重叠，所以优先级
 * 内含在 hit_test 里：先判 CLOSE 再判 HEADER。调用方不要自己拆成三次
 * *_contains 重排顺序——写反了就是「点关闭按钮变成开始拖拽窗口」。
 */
enum woodland_view_card_hit {
    WOODLAND_VIEW_CARD_HIT_NONE = 0,
    WOODLAND_VIEW_CARD_HIT_BODY,
    WOODLAND_VIEW_CARD_HIT_HEADER,
    WOODLAND_VIEW_CARD_HIT_CLOSE,
};

/** 命中测试：坐标与 geometry 同坐标系。 */
enum woodland_view_card_hit woodland_view_card_hit_test(
    const struct woodland_view_card *card, double x, double y);

/**
 * 更新选中 / 悬停 / 关闭按钮悬停态。只有状态真的变化时才重绘卡片。
 */
void woodland_view_card_set_state(struct woodland_view_card *card,
                                  bool selected, bool hovered, bool close_hovered);

/** 拖拽态透明度（1.0 恢复）。 */
void woodland_view_card_set_opacity(struct woodland_view_card *card, float opacity);

/**
 * 移动卡片场景节点（相对 parent）。
 *
 * 只改场景节点，**不改** geometry 返回的布局框：拖拽期间 hit_test / geometry
 * 仍然指向网格原位，持有者靠布局框把卡片放回原处。想让两者同步得显式
 * 重建卡片。
 */
void woodland_view_card_set_position(struct woodland_view_card *card, int x, int y);

/** 抬到同级节点顶部（拖拽时用）。 */
void woodland_view_card_raise(struct woodland_view_card *card);

/** 是否有待消费的 surface commit。 */
bool woodland_view_card_is_dirty(const struct woodland_view_card *card);

/** 清除脏标记（通常紧接一次 capture_thumbnail）。 */
void woodland_view_card_clear_dirty(struct woodland_view_card *card);

/** 当前是否显示着实时缩略图（无 client buffer 时为 false）。 */
bool woodland_view_card_has_thumbnail(const struct woodland_view_card *card);

/**
 * 重新采集缩略图。
 *
 * 没有可用 client buffer 时关闭缩略图并回退到占位轮廓；成功时按卡片当前
 * 尺寸居中显示。缩略图有无发生变化时卡片会自行重绘底板。渲染格式来自
 * 创建卡片时传入的 output（只用于挑格式），所以这里不再收 output。
 */
void woodland_view_card_capture_thumbnail(struct woodland_view_card *card);

#endif /* WOODLAND_VIEW_CARD_H */
