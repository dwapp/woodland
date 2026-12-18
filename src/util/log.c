// SPDX-License-Identifier: GPL-2.0-only
#include "util/log.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

static enum wlr_log_importance verbosity = WLR_SILENT;

void woodland_log_init(enum wlr_log_importance v) {
    verbosity = v;
    wlr_log_init(v, NULL);
}

enum wlr_log_importance woodland_log_get_verbosity(void) {
    return verbosity;
}

enum wlr_log_importance woodland_log_parse_verbosity(const char *value)
{
    if (!value || !*value) {
        return WLR_INFO;
    }
    static const struct {
        const char *name;
        enum wlr_log_importance level;
    } levels[] = {
        {"silent", WLR_SILENT},
        {"error", WLR_ERROR},
        {"info", WLR_INFO},
        {"debug", WLR_DEBUG},
    };
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
        if (strcasecmp(value, levels[i].name) == 0) {
            return levels[i].level;
        }
    }
    return WLR_INFO;
}
