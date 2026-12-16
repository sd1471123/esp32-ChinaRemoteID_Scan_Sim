#ifndef CRID_TIME_H
#define CRID_TIME_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 时间来源
 */
typedef enum {
    CRID_TIME_SRC_NONE = 0,     ///< 未校准（报文绝对时间字段按「未知」发送）
    CRID_TIME_SRC_RTC,          ///< 上电时从 PCF8563 RTC 恢复，尚未被网页覆盖
    CRID_TIME_SRC_BROWSER,      ///< 网页/手机授时（有 RTC 时同时写入 RTC）
} crid_time_src_t;

/**
 * @brief 初始化时间基准：探测 PCF8563 并尝试从 RTC 恢复时间
 *
 * 在 app_main 早期调用一次。没接 RTC / 电池耗尽（VL 置位）时保持未校准，
 * 行为与旧固件完全一致，等网页授时。
 */
void crid_time_init(void);

/**
 * @brief 用浏览器上报的时间校准设备时钟
 *
 * 时间来源有两个：
 *   1. 外接 PCF8563 RTC：上电即在 crid_time_init() 里恢复时间，断电后靠纽扣
 *      电池继续走时；网页授时会用手机时间重新校准并写回 RTC；
 *   2. 网页上报的 Date.now()：没接 RTC（或 RTC 无效）时唯一的时间来源。
 * 授时前所有「绝对时间」类字段一律按标准写「未知」，绝不拿开机计时
 * （1970-01-01 + uptime）冒充真实时间——否则 GB42590 的 System 报文
 * 时间戳会变成「1970 + uptime - 2019」的负数强转，解析出来是 2057 年，
 * 任何能解 System 报文的工具一眼就能看出是假数据。
 *
 * @param epoch_ms Unix 毫秒；0 = 清除校准，明显不合理的值会被拒绝。
 *                 非 0 且被接受时，若 RTC 在线会同时把时间写入 PCF8563。
 * @return true = 已接受（含 0 的清除操作）；false = 值不合理被拒绝，时间基准保持原样
 */
bool crid_time_set_epoch_ms(uint64_t epoch_ms);

/**
 * @brief 当前 Unix 毫秒
 * @return 0 = 从未校准（调用方应写「未知」而不是 0 秒）
 */
uint64_t crid_time_epoch_ms(void);

/**
 * @brief 是否已校准
 */
static inline bool crid_time_synced(void) {
    return crid_time_epoch_ms() != 0;
}

/**
 * @brief 当前时间来源（RTC / 网页授时 / 未校准）
 */
crid_time_src_t crid_time_source(void);

/**
 * @brief 是否检测到 PCF8563 RTC 芯片
 */
bool crid_time_rtc_present(void);

/**
 * @brief RTC 芯片内的时间当前是否有效
 */
bool crid_time_rtc_valid(void);

#ifdef __cplusplus
}
#endif

#endif // CRID_TIME_H
