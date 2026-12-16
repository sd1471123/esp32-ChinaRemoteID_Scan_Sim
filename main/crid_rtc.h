#ifndef CRID_RTC_H
#define CRID_RTC_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file crid_rtc.h
 * @brief PCF8563T / PCF8563 外部 RTC 驱动（I2C，7 位地址 0x51）
 *
 * 设备默认没有 RTC，时间只能靠网页/手机授时；外接 PCF8563 后：
 *   - 上电时 crid_time_init() 从 RTC 恢复 UTC 时间，GB42590 / GB46750 的
 *     时间戳和轨迹日志从一开始就是真实时间，不用等网页连上来；
 *   - 网页授时时 crid_time 会把校准后的时间写回 RTC，断电后由纽扣电池
 *     继续走时（典型 0.25 µA）。
 *
 * 硬件：只接 VCC(3V3) / GND / SDA / SCL 四根线，INT、COT(CLKOUT) 不接。
 * 引脚在 crid_rtc.c 顶部按目标芯片给出：ESP32-S3 = GPIO15/16，ESP32-C5 = GPIO3/26。
 *
 * 时间约定：寄存器里存的是 UTC（与 crid_time 的 Unix 毫秒基准一致），
 * 世纪位 C 按 0 = 2000~2099 解释；年份超出 2000~2099 不写 RTC。
 */

typedef enum {
    CRID_RTC_STATE_NONE = 0,   ///< 总线上没有 PCF8563（未接模块）
    CRID_RTC_STATE_INVALID,    ///< 芯片在响应，但时间无效（VL=1 掉电标志或读数非法）
    CRID_RTC_STATE_OK,         ///< 芯片在，时间有效
} crid_rtc_state_t;

/**
 * @brief 初始化 I2C 总线并探测 PCF8563（幂等，可重复调用）
 *
 * 探测不到芯片不算错误：设备照常工作，只是时间仍要等网页授时。
 *
 * @return ESP_OK          芯片已就绪（s_present = true）
 *         ESP_ERR_NOT_FOUND 总线正常但没有芯片应答
 *         其它               I2C 总线初始化失败
 */
esp_err_t crid_rtc_init(void);

/** @brief 芯片是否在线（crid_rtc_init() 之后有效） */
bool crid_rtc_present(void);

/** @brief 最近一次读到的芯片状态 */
crid_rtc_state_t crid_rtc_state(void);

/**
 * @brief 从 PCF8563 读取当前 UTC 时间
 *
 * 一次连续读 7 个时间寄存器（0x02~0x08），PCF8563 会在读秒寄存器时锁存
 * 全部计数器，不会读到「秒进位到 60、分还没加」的中间态。VL 置位（掉电/
 * 电池耗尽）或 BCD 字段非法时返回 false，不拿错时间去校准系统时钟。
 *
 * @param[out] out_epoch_ms Unix 毫秒
 * @return true = 读到有效时间
 */
bool crid_rtc_read_epoch_ms(uint64_t *out_epoch_ms);

/**
 * @brief 把 UTC 时间写入 PCF8563 并回读校验
 *
 * 写入流程：置 STOP 暂停计数 -> 写 0x02~0x08（秒寄存器 bit7=0 清 VL）->
 * 清 STOP 重新起振 -> 清状态寄存器 2 的 AF/TF 标志。先停再写可以避免
 * 计数器在写一半时进位，也避免秒相位偏差。
 *
 * @param epoch_ms Unix 毫秒；年份必须在 2000~2099 之间
 * @return true = 写入成功且回读时间与写入值相差不超过 2 秒
 */
bool crid_rtc_write_epoch_ms(uint64_t epoch_ms);

/* 显示用本地时区偏移（分钟）：东区为正、西区为负；默认北京时间 UTC+8。
 * 网页/手机授时时会上报手机时区偏移并保存到 NVS（crid/tzoff）。 */
#define RTC_DISPLAY_TZ_OFFSET_MIN 480
#define RTC_TZ_MIN_OFFSET (-720)   /* UTC-12:00 */
#define RTC_TZ_MAX_OFFSET 840      /* UTC+14:00 */

/** @brief 当前显示用本地时区相对 UTC 的分钟偏移；未保存过时返回默认 480 */
int crid_rtc_tz_offset_min(void);

/** @brief 设置并保存显示时区偏移到 NVS（只接受 -720..840，非法值忽略） */
void crid_rtc_tz_set_offset_min(int minutes);

#ifdef __cplusplus
}
#endif

#endif // CRID_RTC_H
