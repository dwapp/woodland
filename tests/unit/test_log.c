#include <assert.h>
#include <wlr/util/log.h>
#include "util/log.h"

int main(void) {
    woodland_log_init(WLR_DEBUG);
    assert(woodland_log_get_verbosity() == WLR_DEBUG);

    woodland_log_init(WLR_ERROR);
    assert(woodland_log_get_verbosity() == WLR_ERROR);

    /* 日志调用不崩溃、返回 0 */
    woodland_log(WLR_ERROR, "test log line %d", 42);

    /* WOODLAND_LOG 解析：大小写不敏感，未知/空串回退 INFO */
    assert(woodland_log_parse_verbosity("silent") == WLR_SILENT);
    assert(woodland_log_parse_verbosity("ERROR") == WLR_ERROR);
    assert(woodland_log_parse_verbosity("Info") == WLR_INFO);
    assert(woodland_log_parse_verbosity("DEBUG") == WLR_DEBUG);
    assert(woodland_log_parse_verbosity("bogus") == WLR_INFO);
    assert(woodland_log_parse_verbosity("") == WLR_INFO);
    assert(woodland_log_parse_verbosity(NULL) == WLR_INFO);
    return 0;
}
