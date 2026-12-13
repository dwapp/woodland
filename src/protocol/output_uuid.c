// SPDX-License-Identifier: GPL-2.0-only
#include "config.h"

/*
 * treeland-output-uuid-unstable-v1 + treeland-output-uuid-head-unstable-v1：
 * 给每个物理输出一个跨会话稳定的不透明 uuid，供 output-manager 等
 * 按 uuid 寻址的协议与 DDE 显示设置持久化逐屏配置。
 *
 * uuid 本身由 output 层生成并持久化在 outputs.json（output_config.c），
 * 本族只做 wl_output / zwlr_output_head_v1 → uuid 的映射广播：
 * 对象创建后立即发一次 uuid 事件，之后永不重发；对象只保存 uuid
 * 字符串副本，不持有输出指针，输出拔出不影响对象存活。
 *
 * 无效入参（wl_output 解析不出 wlr_output、head 已惰性、输出不在
 * 桌面输出集合里）按 Treeland 实现处理：WL_DISPLAY_ERROR_INVALID_OBJECT
 * 致命错误。能走到这里的 wl_output 必然对应桌面输出（非桌面输出
 * 不建 wl_output global），所以"找不到"只剩竞态与伪造两种情况。
 */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/util/log.h>

#include "output.h"
#include "protocol_internal.h"
#include "woodland.h"
#include "treeland-output-uuid-unstable-v1-protocol.h"
#include "treeland-output-uuid-head-unstable-v1-protocol.h"

struct output_uuid_manager_resource {
    struct wl_list link;
    struct wl_resource *resource;
    struct woodland_proto_output_uuid *uuid_proto;
};

struct output_uuid_object {
    struct wl_list link;
    struct wl_resource *resource;
    char uuid[37];
};

struct woodland_proto_output_uuid {
    struct woodland_proto *proto;
    struct wl_global *uuid_global;
    struct wl_global *head_global;
    struct wl_list managers; /* struct output_uuid_manager_resource */
    struct wl_list objects;  /* struct output_uuid_object */
};

static struct woodland_output *output_for_wlr(struct woodland_proto_output_uuid *uuid_proto,
                                              struct wlr_output *wlr_output)
{
    struct woodland_output *output;
    wl_list_for_each(output, &uuid_proto->proto->server->outputs, link)
    {
        if (output->wlr_output == wlr_output) {
            return output;
        }
    }
    return NULL;
}

static void uuid_object_destroy(struct wl_resource *resource)
{
    struct output_uuid_object *object = wl_resource_get_user_data(resource);
    if (!object) {
        return;
    }
    wl_list_remove(&object->link);
    free(object);
}

static void uuid_object_handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static const struct treeland_output_uuid_v1_interface uuid_object_impl = {
    .destroy = uuid_object_handle_destroy,
};

static void create_uuid_object(struct wl_resource *manager_resource, uint32_t id,
                               struct woodland_output *output)
{
    struct woodland_proto_output_uuid *uuid_proto =
        ((struct output_uuid_manager_resource *)wl_resource_get_user_data(manager_resource))
            ->uuid_proto;

    struct wl_resource *resource = wl_resource_create(
        wl_resource_get_client(manager_resource), &treeland_output_uuid_v1_interface,
        wl_resource_get_version(manager_resource), id);
    if (!resource) {
        wl_resource_post_no_memory(manager_resource);
        return;
    }

    struct output_uuid_object *object = calloc(1, sizeof(*object));
    if (!object) {
        wl_resource_destroy(resource);
        wl_resource_post_no_memory(manager_resource);
        return;
    }
    memcpy(object->uuid, output->uuid, sizeof(object->uuid));
    object->resource = resource;
    wl_list_insert(&uuid_proto->objects, &object->link);

    wl_resource_set_implementation(resource, &uuid_object_impl, object, uuid_object_destroy);
    treeland_output_uuid_v1_send_uuid(resource, object->uuid);
}

static void manager_handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void uuid_manager_handle_get_uuid(struct wl_client *client,
                                         struct wl_resource *resource, uint32_t id,
                                         struct wl_resource *output_resource)
{
    (void)client;
    struct output_uuid_manager_resource *manager = wl_resource_get_user_data(resource);

    struct wlr_output *wlr_output = wlr_output_from_resource(output_resource);
    if (!wlr_output) {
        wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                               "Invalid wl_output resource");
        return;
    }

    struct woodland_output *output = output_for_wlr(manager->uuid_proto, wlr_output);
    if (!output || !output->uuid[0]) {
        wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT, "Output not found");
        return;
    }

    create_uuid_object(resource, id, output);
}

static const struct treeland_output_uuid_manager_v1_interface uuid_manager_impl = {
    .destroy = manager_handle_destroy,
    .get_uuid = uuid_manager_handle_get_uuid,
};

static void head_manager_handle_get_uuid(struct wl_client *client,
                                         struct wl_resource *resource, uint32_t id,
                                         struct wl_resource *head_resource)
{
    (void)client;
    struct output_uuid_manager_resource *manager = wl_resource_get_user_data(resource);

    /*
     * wlroots 把所属 wlr_output_head_v1 放在 head resource 的 user data；
     * head 销毁后置 NULL（types/wlr_output_management_v1.c 的 head_destroy），
     * 所以 NULL 即惰性 head。
     */
    struct wlr_output_head_v1 *head = wl_resource_get_user_data(head_resource);
    if (!head || !head->state.output) {
        wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                               "Invalid wlr output head resource");
        return;
    }

    struct woodland_output *output = output_for_wlr(manager->uuid_proto, head->state.output);
    if (!output || !output->uuid[0]) {
        wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT, "Output not found");
        return;
    }

    create_uuid_object(resource, id, output);
}

static const struct treeland_output_uuid_head_manager_v1_interface head_manager_impl = {
    .destroy = manager_handle_destroy,
    .get_uuid = head_manager_handle_get_uuid,
};

static void manager_resource_destroy(struct wl_resource *resource)
{
    struct output_uuid_manager_resource *manager = wl_resource_get_user_data(resource);
    if (!manager) {
        return;
    }
    wl_list_remove(&manager->link);
    free(manager);
}

static void manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id,
                         const struct wl_interface *interface, const void *implementation)
{
    struct woodland_proto_output_uuid *uuid_proto = data;
    if (version > 1) {
        version = 1;
    }

    struct output_uuid_manager_resource *manager = calloc(1, sizeof(*manager));
    if (!manager) {
        wl_client_post_no_memory(client);
        return;
    }
    manager->uuid_proto = uuid_proto;
    manager->resource = wl_resource_create(client, interface, version, id);
    if (!manager->resource) {
        free(manager);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(manager->resource, implementation, manager,
                                   manager_resource_destroy);
    wl_list_insert(&uuid_proto->managers, &manager->link);
}

static void uuid_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    manager_bind(client, data, version, id, &treeland_output_uuid_manager_v1_interface,
                 &uuid_manager_impl);
}

static void head_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    manager_bind(client, data, version, id, &treeland_output_uuid_head_manager_v1_interface,
                 &head_manager_impl);
}

bool woodland_proto_output_uuid_init(struct woodland_proto *proto)
{
    struct woodland_proto_output_uuid *uuid_proto = calloc(1, sizeof(*uuid_proto));
    if (!uuid_proto) {
        wlr_log(WLR_ERROR, "cannot allocate output_uuid protocol state");
        return false;
    }
    uuid_proto->proto = proto;
    wl_list_init(&uuid_proto->managers);
    wl_list_init(&uuid_proto->objects);
    proto->output_uuid = uuid_proto;

    uuid_proto->uuid_global = wl_global_create(proto->server->display,
                                               &treeland_output_uuid_manager_v1_interface, 1,
                                               uuid_proto, uuid_manager_bind);
    if (!uuid_proto->uuid_global) {
        wlr_log(WLR_ERROR, "failed to create treeland_output_uuid_manager_v1 global");
        goto err;
    }

    uuid_proto->head_global = wl_global_create(proto->server->display,
                                               &treeland_output_uuid_head_manager_v1_interface, 1,
                                               uuid_proto, head_manager_bind);
    if (!uuid_proto->head_global) {
        wlr_log(WLR_ERROR, "failed to create treeland_output_uuid_head_manager_v1 global");
        goto err;
    }

    wlr_log(WLR_INFO, "treeland_output_uuid_manager_v1 global advertised");
    return true;

err:
    woodland_proto_output_uuid_finish(proto);
    return false;
}

void woodland_proto_output_uuid_finish(struct woodland_proto *proto)
{
    struct woodland_proto_output_uuid *uuid_proto = proto->output_uuid;
    if (!uuid_proto) {
        return;
    }

    if (uuid_proto->uuid_global) {
        wl_global_destroy(uuid_proto->uuid_global);
        uuid_proto->uuid_global = NULL;
    }
    if (uuid_proto->head_global) {
        wl_global_destroy(uuid_proto->head_global);
        uuid_proto->head_global = NULL;
    }

    struct output_uuid_object *object, *object_tmp;
    wl_list_for_each_safe(object, object_tmp, &uuid_proto->objects, link)
    {
        wl_resource_destroy(object->resource);
    }

    struct output_uuid_manager_resource *manager, *manager_tmp;
    wl_list_for_each_safe(manager, manager_tmp, &uuid_proto->managers, link)
    {
        wl_resource_destroy(manager->resource);
    }

    free(uuid_proto);
    proto->output_uuid = NULL;
}
