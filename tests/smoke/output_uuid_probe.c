// SPDX-License-Identifier: GPL-2.0-only
/*
 * treeland-output-uuid 冒烟探针。
 *
 * 断言四件事：
 *   1. 两个 uuid manager global 都在广播；
 *   2. 经 wl_output 取到的 uuid 格式合法（36 字节小写 8-4-4-4-12），
 *      不同输出互不相同，同一输出重复取结果一致；
 *   3. 经 zwlr_output_head_v1 取到的 uuid 集合与 wl_output 入口一致
 *      （两个入口对同一物理设备必须返回同一 uuid）；
 *   4. 把全部 uuid 排序后以 "UUID <uuid>" 逐行打出，供脚本在重启
 *      合成器后比对持久化（outputs.json）是否稳住同一批 uuid。
 *
 * 退出码：0 全部通过；1 断言失败；77 环境不支持（manager 缺失或
 * 没有 wl_output）。
 */
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

#include "treeland-output-uuid-unstable-v1-client-protocol.h"
#include "treeland-output-uuid-head-unstable-v1-client-protocol.h"
#include "uuid-wlr-output-management-client-protocol.h"

#define MAX_OUTPUTS 8
#define WAIT_MS 3000

struct uuid_slot {
    char value[37];
    bool received;
};

static struct wl_output *outputs[MAX_OUTPUTS];
static int n_outputs;
static struct zwlr_output_head_v1 *heads[MAX_OUTPUTS];
static int n_heads;
static struct treeland_output_uuid_manager_v1 *uuid_manager;
static struct treeland_output_uuid_head_manager_v1 *head_manager;
static struct zwlr_output_manager_v1 *output_manager;

static void pump(struct wl_display *display, int ms)
{
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        wl_display_dispatch_pending(display);
        wl_display_flush(display);

        struct pollfd pfd = {
            .fd = wl_display_get_fd(display),
            .events = POLLIN,
        };
        if (poll(&pfd, 1, 10) > 0 && (pfd.revents & POLLIN)) {
            if (wl_display_dispatch(display) < 0) {
                return;
            }
        }

        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
        if (elapsed >= ms) {
            return;
        }
    }
}

static bool uuid_format_valid(const char *uuid)
{
    if (!uuid || strlen(uuid) != 36) {
        return false;
    }
    for (size_t i = 0; i < 36; i++) {
        char c = uuid[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') {
                return false;
            }
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

static void uuid_handle_uuid(void *data, struct treeland_output_uuid_v1 *object,
                             const char *uuid)
{
    (void)object;
    struct uuid_slot *slot = data;
    snprintf(slot->value, sizeof(slot->value), "%s", uuid ? uuid : "");
    slot->received = true;
}

static const struct treeland_output_uuid_v1_listener uuid_listener = {
    .uuid = uuid_handle_uuid,
};

/* head 的其余事件本探针不关心，但 listener 里留 NULL 会在事件到达时
 * 被 libwayland 当作空函数指针调用而 abort，必须全部给空实现。 */
static void head_handle_noop_str(void *data, struct zwlr_output_head_v1 *head, const char *value)
{
    (void)data;
    (void)head;
    (void)value;
}

static void head_handle_noop_2i(void *data, struct zwlr_output_head_v1 *head, int32_t a, int32_t b)
{
    (void)data;
    (void)head;
    (void)a;
    (void)b;
}

static void head_handle_noop_mode(void *data, struct zwlr_output_head_v1 *head,
                                  struct zwlr_output_mode_v1 *mode)
{
    (void)data;
    (void)head;
    (void)mode;
}

static void head_handle_noop_u32(void *data, struct zwlr_output_head_v1 *head, uint32_t value)
{
    (void)data;
    (void)head;
    (void)value;
}

static void head_handle_noop_i32(void *data, struct zwlr_output_head_v1 *head, int32_t value)
{
    (void)data;
    (void)head;
    (void)value;
}

static void head_handle_noop_fixed(void *data, struct zwlr_output_head_v1 *head, wl_fixed_t value)
{
    (void)data;
    (void)head;
    (void)value;
}

static void head_handle_finished(void *data, struct zwlr_output_head_v1 *head)
{
    (void)data;
    zwlr_output_head_v1_destroy(head);
}

static const struct zwlr_output_head_v1_listener head_listener = {
    .name = head_handle_noop_str,
    .description = head_handle_noop_str,
    .physical_size = head_handle_noop_2i,
    .mode = head_handle_noop_mode,
    .enabled = head_handle_noop_i32,
    .current_mode = head_handle_noop_mode,
    .position = head_handle_noop_2i,
    .transform = head_handle_noop_i32,
    .scale = head_handle_noop_fixed,
    .finished = head_handle_finished,
    .make = head_handle_noop_str,
    .model = head_handle_noop_str,
    .serial_number = head_handle_noop_str,
    .adaptive_sync = head_handle_noop_u32,
};

static void manager_handle_head(void *data, struct zwlr_output_manager_v1 *manager,
                                struct zwlr_output_head_v1 *head)
{
    (void)data;
    (void)manager;
    zwlr_output_head_v1_add_listener(head, &head_listener, NULL);
    if (n_heads < MAX_OUTPUTS) {
        heads[n_heads++] = head;
    }
}

static void manager_handle_done(void *data, struct zwlr_output_manager_v1 *manager,
                                uint32_t serial)
{
    (void)data;
    (void)manager;
    (void)serial;
}

static void manager_handle_finished(void *data, struct zwlr_output_manager_v1 *manager)
{
    (void)data;
    (void)manager;
}

static const struct zwlr_output_manager_v1_listener manager_listener = {
    .head = manager_handle_head,
    .done = manager_handle_done,
    .finished = manager_handle_finished,
};

static void registry_handle_global(void *data, struct wl_registry *registry, uint32_t name,
                                   const char *interface, uint32_t version)
{
    (void)data;
    if (strcmp(interface, wl_output_interface.name) == 0) {
        if (n_outputs < MAX_OUTPUTS) {
            outputs[n_outputs++] =
                wl_registry_bind(registry, name, &wl_output_interface, version < 4 ? version : 4);
        }
    } else if (strcmp(interface, treeland_output_uuid_manager_v1_interface.name) == 0) {
        uuid_manager = wl_registry_bind(registry, name,
                                        &treeland_output_uuid_manager_v1_interface, 1);
    } else if (strcmp(interface, treeland_output_uuid_head_manager_v1_interface.name) == 0) {
        head_manager = wl_registry_bind(registry, name,
                                        &treeland_output_uuid_head_manager_v1_interface, 1);
    } else if (strcmp(interface, zwlr_output_manager_v1_interface.name) == 0) {
        output_manager =
            wl_registry_bind(registry, name, &zwlr_output_manager_v1_interface, version);
        zwlr_output_manager_v1_add_listener(output_manager, &manager_listener, NULL);
    }
}

static void registry_handle_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

static int fail(const char *message)
{
    fprintf(stderr, "FAIL: %s\n", message);
    return 1;
}

static bool set_contains(char set[][37], int count, const char *uuid)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(set[i], uuid) == 0) {
            return true;
        }
    }
    return false;
}

static int compare_uuids(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int main(void)
{
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) {
        fprintf(stderr, "cannot connect to wayland display\n");
        return 77;
    }

    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    /* 第二轮 roundtrip 收 output-manager 的 head 事件 */
    wl_display_roundtrip(display);
    pump(display, 200);

    if (!uuid_manager || !head_manager) {
        fprintf(stderr, "uuid managers not advertised\n");
        return 77;
    }
    if (n_outputs == 0) {
        fprintf(stderr, "no wl_output advertised\n");
        return 77;
    }
    if (!output_manager || n_heads == 0) {
        fprintf(stderr, "no wlr output heads advertised\n");
        return 77;
    }

    /* 经 wl_output 入口逐个取 uuid */
    char by_output[MAX_OUTPUTS][37];
    for (int i = 0; i < n_outputs; i++) {
        struct uuid_slot slot = {0};
        struct treeland_output_uuid_v1 *object =
            treeland_output_uuid_manager_v1_get_uuid(uuid_manager, outputs[i]);
        treeland_output_uuid_v1_add_listener(object, &uuid_listener, &slot);
        pump(display, WAIT_MS / 10);
        if (!slot.received) {
            return fail("no uuid event via wl_output entry point");
        }
        if (!uuid_format_valid(slot.value)) {
            return fail("uuid via wl_output has invalid format");
        }
        memcpy(by_output[i], slot.value, sizeof(by_output[i]));

        /* 同一输出重复取必须一致 */
        struct uuid_slot again = {0};
        struct treeland_output_uuid_v1 *second =
            treeland_output_uuid_manager_v1_get_uuid(uuid_manager, outputs[i]);
        treeland_output_uuid_v1_add_listener(second, &uuid_listener, &again);
        pump(display, WAIT_MS / 10);
        if (!again.received || strcmp(again.value, slot.value) != 0) {
            return fail("repeated get_uuid on same output disagrees");
        }
        treeland_output_uuid_v1_destroy(object);
        treeland_output_uuid_v1_destroy(second);
    }

    for (int i = 0; i < n_outputs; i++) {
        for (int j = i + 1; j < n_outputs; j++) {
            if (strcmp(by_output[i], by_output[j]) == 0) {
                return fail("two outputs share the same uuid");
            }
        }
    }

    /* 经 head 入口取 uuid，集合必须与 wl_output 入口一致 */
    if (n_heads != n_outputs) {
        return fail("head count does not match output count");
    }
    for (int i = 0; i < n_heads; i++) {
        struct uuid_slot slot = {0};
        struct treeland_output_uuid_v1 *object =
            treeland_output_uuid_head_manager_v1_get_uuid(head_manager, heads[i]);
        treeland_output_uuid_v1_add_listener(object, &uuid_listener, &slot);
        pump(display, WAIT_MS / 10);
        if (!slot.received) {
            return fail("no uuid event via head entry point");
        }
        if (!set_contains(by_output, n_outputs, slot.value)) {
            return fail("uuid via head entry point not in wl_output set");
        }
        treeland_output_uuid_v1_destroy(object);
    }

    qsort(by_output, (size_t)n_outputs, sizeof(by_output[0]), compare_uuids);
    for (int i = 0; i < n_outputs; i++) {
        printf("UUID %s\n", by_output[i]);
    }
    fflush(stdout);

    wl_display_disconnect(display);
    return 0;
}
