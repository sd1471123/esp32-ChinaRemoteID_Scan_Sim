#ifndef CRID_ALERT_H
#define CRID_ALERT_H

#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"
#include "crid_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file crid_alert.h
 * @brief 接收模式声光提示：蜂鸣器（普通 GPIO）+ 板载 WS2812 RGB（RMT）
 *
 * 收到无人机信号时按在线目标数响 1 / 2 / 3 声并同步闪灯（同一节奏，60 ms 亮/灭）。
 * 蜂鸣器与 LED 的开关、针脚都可在网页配置并写入 NVS，默认取本文件给出的板级针脚：
 *   ESP32-C5：蜂鸣器 GPIO25、LED GPIO27（板载 WS2812）
 *   ESP32-S3：蜂鸣器 GPIO25、LED GPIO48（板载 WS2812）
 * 针脚填 -1 表示不驱动该外设。
 */

#if defined(CONFIG_IDF_TARGET_ESP32C5)
#define CRID_ALERT_DEFAULT_BUZZER_PIN 25
#define CRID_ALERT_DEFAULT_LED_PIN    27
#define CRID_ALERT_MAX_GPIO           28
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
#define CRID_ALERT_DEFAULT_BUZZER_PIN 25
#define CRID_ALERT_DEFAULT_LED_PIN    48
#define CRID_ALERT_MAX_GPIO           48
#else
#define CRID_ALERT_DEFAULT_BUZZER_PIN 25
#define CRID_ALERT_DEFAULT_LED_PIN    -1
#define CRID_ALERT_MAX_GPIO           48
#endif

/* 开机「有屏」判定键：面板 LEFT / RIGHT（低有效，内部上拉）。
 * 与双模启动菜单里用来切换 SDR / C-RID 的两个键一致；开机时按下其中之一，
 * 即认定这台设备带屏幕，自动关闭 LED 提示。 */
#define CRID_ALERT_KEY_LEFT_PIN       0
#define CRID_ALERT_KEY_RIGHT_PIN      1

int crid_alert_default_buzzer_pin(void);
int crid_alert_default_led_pin(void);
int crid_alert_max_gpio(void);

/**
 * @brief 网页针脚下拉的候选与说明
 *
 * crid_alert_pin_usable(gpio)：该 GPIO 能否用作蜂鸣器 / LED 输出脚
 *   （排除芯片保留的 Flash/PSRAM、USB、UART0、strapping、未引出脚；
 *     -1 不在此判断，由网页单独作为「不驱动」选项）。
 * crid_alert_pin_note(role, gpio)：返回占用说明（"板载默认"、"RTC I2C 占用"、
 *   "LEFT/RIGHT 键" 等），空闲脚返回 ""。
 * role：0 = 蜂鸣器，1 = LED。
 */
bool crid_alert_pin_usable(int gpio);
const char *crid_alert_pin_note(int role, int gpio);

/**
 * @brief 开机检测 LEFT / RIGHT 键：window_ms 内任意时刻按下即返回 true（判定为有屏）
 *
 * 只做一次采样，结束后释放两个键所在引脚，不干扰其它功能。
 */
bool crid_alert_boot_screen_keys(uint32_t window_ms);

/** @brief 创建提示任务（上电调用一次；不驱动任何外设，直到 apply） */
void crid_alert_init(void);

/**
 * @brief 应用配置里的开关与针脚（开机、网页保存、恢复初始后调用，可重复调用）
 *
 * 先停掉旧外设并释放引脚，再按新配置重新初始化；关闭或针脚为 -1 时不驱动。
 */
void crid_alert_apply(const cn_crid_config_t *cfg);

/** @brief 触发一次提示：1 声/1 下、2 声/2 下、>=3 统一 3 声/3 下 */
void crid_alert_rx(int online);

/** @brief 立即停止并关闭输出（蜂鸣器拉低、LED 熄灭） */
void crid_alert_all_off(void);

#ifdef __cplusplus
}
#endif

#endif // CRID_ALERT_H
