/**
 * @file crid_rtc.c
 * @brief PCF8563T / PCF8563 外部 RTC 驱动（I2C，7 位地址 0x51）
 *
 * 寄存器（只用时间相关的几个）：
 *   0x00 控制/状态 1   bit5 STOP = 1 暂停计数并复位分频链
 *   0x01 控制/状态 2   bit3 AF / bit2 TF 报警、定时标志（写 0 清除）
 *   0x02 秒            bit7 VL 电压低标志（=1 表示掉电后时间不可信）
 *   0x03 分
 *   0x04 时
 *   0x05 日
 *   0x06 星期          0~6（不是 BCD）
 *   0x07 月            bit7 世纪位 C
 *   0x08 年            00~99
 *   0x0D CLKOUT 控制   bit7 FE = 1 输出 32.768 kHz（不用时关掉）
 * 时间寄存器全部是 BCD 码；一次从 0x02 连读 7 字节，芯片会在读秒时锁存
 * 全部计数器，不会读到进位中间态。
 */

#include "crid_rtc.h"

#include "driver/i2c_master.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <string.h>

static const char *TAG = "CN_C-RID_RTC";

#define PCF8563_I2C_ADDR        0x51    // 7 位地址（写 0xA2 / 读 0xA3）
#define PCF8563_I2C_HZ          100000  // 100 kHz：杜邦线、模块自带上拉下最稳，芯片支持到 400 kHz
#define PCF8563_I2C_TIMEOUT_MS  100

#define PCF8563_REG_CTRL1       0x00
#define PCF8563_REG_CTRL2       0x01
#define PCF8563_REG_SECONDS     0x02
#define PCF8563_REG_CLKOUT      0x0D

#define PCF8563_CTRL1_STOP      0x20
#define PCF8563_SEC_VL          0x80
#define PCF8563_MONTH_CENTURY   0x80

// 允许的时间窗口，与 crid_time 保持一致：2023-01-01 ~ 2100-01-01（RTC 只能表示到 2099 年）
#define RTC_EPOCH_MIN_MS        1672531200000ULL
#define RTC_EPOCH_MAX_MS        4102444800000ULL

/* PCF8563T 接线引脚（独立版没有 board.h，引脚集中在这里，换脚只改这两组宏）。
 * 只接 VCC(3V3) / GND / SDA / SCL，INT、COT 不接。
 *
 * ESP32-S3（57x28 板，N16R8）：已占用 0/1/8/9/24 按键、4/5/6/7/10/23 屏、
 *   25 蜂鸣器、48 RGB、0 BOOT；不能用 3/45/46 strapping、19/20 USB、
 *   26~32 Flash/PSRAM、33~37（八线 PSRAM）。GPIO15/16 在排针上且相邻。
 *
 * ESP32-C5：已占用 0/1/8/9/24 按键、4/5/6/7/10/23 屏、25 蜂鸣器、27 RGB、28 BOOT；
 *   不能用 2/7/27/28 strapping、11/12 UART0（板载 USB 转串口）、13/14 原生 USB、
 *   16~22 SPI Flash/PSRAM、15 在带 PSRAM 的模组上是 SPICS1（排针 NC）。
 *   剩 GPIO3（DevKitC J1-4）和 GPIO26（J1-12）可用。 */
#if CONFIG_IDF_TARGET_ESP32S3
#define RTC_I2C_SDA_PIN 15
#define RTC_I2C_SCL_PIN 16
#else
#define RTC_I2C_SDA_PIN 3
#define RTC_I2C_SCL_PIN 26
#endif

static i2c_master_bus_handle_t s_bus;      // I2C 主机总线
static i2c_master_dev_handle_t s_dev;      // PCF8563 设备句柄
static SemaphoreHandle_t s_lock;           // 保护「先 STOP -> 写 -> 清 STOP」这类多步事务
static bool s_inited;
static bool s_present;
static crid_rtc_state_t s_state = CRID_RTC_STATE_NONE;

/* ---------------- 基础工具 ---------------- */

static inline bool rtc_lock(void) {
    if (s_lock == NULL) return true;
    return xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE;
}

static inline void rtc_unlock(void) {
    if (s_lock != NULL) xSemaphoreGive(s_lock);
}

static esp_err_t reg_write(uint8_t reg, uint8_t val) {
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), PCF8563_I2C_TIMEOUT_MS);
}

static esp_err_t reg_read(uint8_t reg, uint8_t *out, size_t len) {
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, len, PCF8563_I2C_TIMEOUT_MS);
}

static inline uint8_t to_bcd(uint8_t v) {
    return (uint8_t)(((v / 10u) << 4) | (v % 10u));
}

static inline bool bcd_ok(uint8_t b) {
    return (b >> 4) <= 9u && (b & 0x0Fu) <= 9u;
}

static inline uint8_t from_bcd(uint8_t b) {
    return (uint8_t)((b >> 4) * 10u + (b & 0x0Fu));
}

static bool is_leap_year(int y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static unsigned days_in_month(int y, unsigned m) {
    static const uint8_t k_dim[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1u || m > 12u) return 0;
    if (m == 2u && is_leap_year(y)) return 29u;
    return k_dim[m - 1u];
}

/* 公历日期 <-> 1970-01-01 起的天数（Howard Hinnant 算法，不依赖 libc 时区）。 */
static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= (m <= 2u) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * ((m > 2u) ? (m - 3u) : (m + 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *out_y, unsigned *out_m, unsigned *out_d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const int64_t y = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const unsigned mp = (5u * doy + 2u) / 153u;
    const unsigned d = doy - (153u * mp + 2u) / 5u + 1u;
    const unsigned m = (mp < 10u) ? (mp + 3u) : (mp - 9u);
    *out_y = (int)(y + ((m <= 2u) ? 1 : 0));
    *out_m = m;
    *out_d = d;
}

/* ---------------- 时间寄存器编解码 ---------------- */

/**
 * @brief 解析 0x02~0x08 共 7 个字节
 * @return true = 时间有效
 */
static bool decode_regs(const uint8_t b[7], uint64_t *out_ms) {
    // 秒寄存器 bit7 = VL：掉电/电池耗尽后置位，此时时钟不可信
    if (b[0] & PCF8563_SEC_VL) return false;

    const uint8_t raw_sec   = b[0] & 0x7Fu;
    const uint8_t raw_min   = b[1] & 0x7Fu;
    const uint8_t raw_hour  = b[2] & 0x3Fu;
    const uint8_t raw_day   = b[3] & 0x3Fu;
    const uint8_t raw_month = b[5] & 0x1Fu;
    const uint8_t raw_year  = b[6];

    if (!bcd_ok(raw_sec) || !bcd_ok(raw_min) || !bcd_ok(raw_hour) ||
        !bcd_ok(raw_day) || !bcd_ok(raw_month) || !bcd_ok(raw_year)) {
        return false;
    }

    const unsigned sec   = from_bcd(raw_sec);
    const unsigned min   = from_bcd(raw_min);
    const unsigned hour  = from_bcd(raw_hour);
    const unsigned day   = from_bcd(raw_day);
    const unsigned month = from_bcd(raw_month);
    const unsigned yy    = from_bcd(raw_year);
    // 世纪位 C：0 = 2000~2099（本驱动只写这一段），1 = 1900~1999（视为无效）
    const int year = ((b[5] & PCF8563_MONTH_CENTURY) ? 1900 : 2000) + (int)yy;

    if (sec > 59u || min > 59u || hour > 23u) return false;
    if (month < 1u || month > 12u) return false;
    if (day < 1u || day > days_in_month(year, month)) return false;
    if (year < 2023 || year > 2099) return false;

    const int64_t days = days_from_civil(year, month, day);
    const int64_t epoch_s = days * 86400 + (int64_t)hour * 3600 + (int64_t)min * 60 + (int64_t)sec;
    if (epoch_s <= 0) return false;

    const uint64_t ms = (uint64_t)epoch_s * 1000ULL;
    if (ms < RTC_EPOCH_MIN_MS || ms >= RTC_EPOCH_MAX_MS) return false;

    *out_ms = ms;
    return true;
}

/**
 * @brief 把 Unix 毫秒编码成 0x02~0x08 的 7 个寄存器值
 * @return false = 年份超出 PCF8563 可表示范围（2000~2099）
 */
static bool encode_regs(uint64_t epoch_ms, uint8_t out[7]) {
    const uint64_t sec = epoch_ms / 1000ULL;
    const int64_t days = (int64_t)(sec / 86400ULL);
    const uint32_t sod = (uint32_t)(sec % 86400ULL);

    int year = 0;
    unsigned month = 0, day = 0;
    civil_from_days(days, &year, &month, &day);
    if (year < 2000 || year > 2099) return false;

    const unsigned hour = sod / 3600u;
    const unsigned min  = (sod % 3600u) / 60u;
    const unsigned s    = sod % 60u;

    // 1970-01-01 是星期四；PCF8563 星期寄存器 0~6 由用户定义，这里约定 0 = 周日
    int wday = (int)((days + 4) % 7);
    if (wday < 0) wday += 7;

    out[0] = to_bcd((uint8_t)s);                        // 秒，bit7 VL = 0（写 0 清掉掉电标志）
    out[1] = to_bcd((uint8_t)min);
    out[2] = to_bcd((uint8_t)hour);
    out[3] = to_bcd((uint8_t)day);
    out[4] = (uint8_t)wday;
    out[5] = to_bcd((uint8_t)month);                    // 世纪位 C = 0 -> 2000~2099
    out[6] = to_bcd((uint8_t)(year % 100));
    return true;
}

/* ---------------- 对外接口 ---------------- */

esp_err_t crid_rtc_init(void) {
    if (s_inited) return s_present ? ESP_OK : ESP_ERR_NOT_FOUND;

    if (s_lock == NULL) s_lock = xSemaphoreCreateMutex();

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = (gpio_num_t)RTC_I2C_SDA_PIN,
        .scl_io_num = (gpio_num_t)RTC_I2C_SCL_PIN,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   // 模块自带 4.7k~10k 上拉最好；内部弱上拉只是兜底
    };

    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C 总线初始化失败 (SDA=GPIO%d SCL=GPIO%d): %s",
                 RTC_I2C_SDA_PIN, RTC_I2C_SCL_PIN, esp_err_to_name(err));
        s_bus = NULL;
        s_inited = true;
        return err;
    }

    // 探测 0x51：不应答说明没接模块（或接线/供电不对）。没有 RTC 是正常配置，
    // 只提示一句，不初始化失败、不影响 RID 其它功能。
    err = i2c_master_probe(s_bus, PCF8563_I2C_ADDR, PCF8563_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "未检测到 PCF8563 (SDA=GPIO%d SCL=GPIO%d, addr=0x%02X)：继续无 RTC 运行，时间由网页授时提供",
                 RTC_I2C_SDA_PIN, RTC_I2C_SCL_PIN, PCF8563_I2C_ADDR);
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        s_present = false;
        s_state = CRID_RTC_STATE_NONE;
        s_inited = true;
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PCF8563_I2C_ADDR,
        .scl_speed_hz = PCF8563_I2C_HZ,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PCF8563 设备注册失败: %s", esp_err_to_name(err));
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        s_present = false;
        s_inited = true;
        return err;
    }

    s_present = true;
    s_state = CRID_RTC_STATE_INVALID;   // 先按无效处理，下面读到有效时间再改 OK

    // 清报警/定时标志与中断使能；关闭 CLKOUT（FE=0），COT 悬空时不输出 32.768 kHz，
    // 既省电又少一个干扰源；控制寄存器 1 写 0：正常模式、振荡器运行（清 STOP/TEST）。
    (void)reg_write(PCF8563_REG_CTRL2, 0x00);
    (void)reg_write(PCF8563_REG_CLKOUT, 0x00);
    (void)reg_write(PCF8563_REG_CTRL1, 0x00);

    s_inited = true;
    ESP_LOGI(TAG, "已检测到 PCF8563 RTC (SDA=GPIO%d SCL=GPIO%d, addr=0x%02X, %d Hz)",
             RTC_I2C_SDA_PIN, RTC_I2C_SCL_PIN, PCF8563_I2C_ADDR, PCF8563_I2C_HZ);

    // 读一次确定当前状态（OK / INVALID：VL 置位等）
    uint64_t probe_ms = 0;
    (void)crid_rtc_read_epoch_ms(&probe_ms);
    return ESP_OK;
}

bool crid_rtc_present(void) {
    return s_present;
}

crid_rtc_state_t crid_rtc_state(void) {
    return s_state;
}

bool crid_rtc_read_epoch_ms(uint64_t *out_epoch_ms) {
    if (out_epoch_ms == NULL) return false;
    *out_epoch_ms = 0;
    if (!s_present || s_dev == NULL) return false;

    uint8_t b[7] = {0};
    if (!rtc_lock()) return false;
    esp_err_t err = reg_read(PCF8563_REG_SECONDS, b, sizeof(b));
    rtc_unlock();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "读取 PCF8563 失败: %s", esp_err_to_name(err));
        return false;
    }

    uint64_t ms = 0;
    if (!decode_regs(b, &ms)) {
        s_state = CRID_RTC_STATE_INVALID;
        return false;
    }

    s_state = CRID_RTC_STATE_OK;
    *out_epoch_ms = ms;
    return true;
}

bool crid_rtc_write_epoch_ms(uint64_t epoch_ms) {
    if (!s_present || s_dev == NULL) return false;

    // 与 crid_time 相同的合理区间：超出 2000~2099 的年份 PCF8563 表示不了
    if (epoch_ms < RTC_EPOCH_MIN_MS || epoch_ms >= RTC_EPOCH_MAX_MS) {
        ESP_LOGW(TAG, "时间 %llu ms 超出 PCF8563 可表示范围，未写入 RTC",
                 (unsigned long long)epoch_ms);
        return false;
    }

    uint8_t regs[7] = {0};
    if (!encode_regs(epoch_ms, regs)) {
        ESP_LOGW(TAG, "时间 %llu ms 无法编码进 PCF8563（年份需在 2000~2099）",
                 (unsigned long long)epoch_ms);
        return false;
    }

    if (!rtc_lock()) return false;

    // 先 STOP 暂停计数并复位分频链，写完再清 STOP 重新起振：
    // 避免写一半时秒进位，也避免写入后第一个秒长只有半个周期。
    esp_err_t err = reg_write(PCF8563_REG_CTRL1, PCF8563_CTRL1_STOP);
    if (err == ESP_OK) {
        // 一次写 0x02~0x08（寄存器地址自动递增）；秒寄存器 bit7 VL=0，顺带清掉掉电标志
        uint8_t buf[8];
        buf[0] = PCF8563_REG_SECONDS;
        memcpy(&buf[1], regs, sizeof(regs));
        err = i2c_master_transmit(s_dev, buf, sizeof(buf), PCF8563_I2C_TIMEOUT_MS);
    }
    // 无论上面成败都要清 STOP，否则写失败时 RTC 会一直停振
    esp_err_t start_err = reg_write(PCF8563_REG_CTRL1, 0x00);
    if (err == ESP_OK) {
        err = start_err;
    }
    if (err == ESP_OK) {
        (void)reg_write(PCF8563_REG_CTRL2, 0x00);   // 清 AF/TF 标志
    }
    rtc_unlock();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "写入 PCF8563 失败: %s", esp_err_to_name(err));
        return false;
    }

    // 回读校验：正常应只差 0~1 秒；差值过大说明写进去的值不对
    uint64_t back_ms = 0;
    if (!crid_rtc_read_epoch_ms(&back_ms)) {
        ESP_LOGW(TAG, "PCF8563 写入后回读不到有效时间");
        return false;
    }
    const int64_t diff_ms = (int64_t)back_ms - (int64_t)(epoch_ms - epoch_ms % 1000ULL);
    if (diff_ms < -2000 || diff_ms > 3000) {
        ESP_LOGW(TAG, "PCF8563 回读校验不一致：写入 %llu，读回 %llu",
                 (unsigned long long)epoch_ms, (unsigned long long)back_ms);
        return false;
    }

    s_state = CRID_RTC_STATE_OK;
    return true;
}

/* ---------------- 显示时区偏移（网页授时时上报，存 NVS） ---------------- */

#define RTC_TZ_NVS_NAMESPACE "crid"
#define RTC_TZ_NVS_KEY       "tzoff"

static int s_tz_offset_min;
static bool s_tz_loaded;

static int tz_load(void) {
    if (s_tz_loaded) return s_tz_offset_min;
    s_tz_loaded = true;
    s_tz_offset_min = RTC_DISPLAY_TZ_OFFSET_MIN;
    nvs_handle_t h;
    if (nvs_open(RTC_TZ_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(h, RTC_TZ_NVS_KEY, &v) == ESP_OK &&
            v >= RTC_TZ_MIN_OFFSET && v <= RTC_TZ_MAX_OFFSET) {
            s_tz_offset_min = (int)v;
        }
        nvs_close(h);
    }
    return s_tz_offset_min;
}

int crid_rtc_tz_offset_min(void) {
    return tz_load();
}

void crid_rtc_tz_set_offset_min(int minutes) {
    if (minutes < RTC_TZ_MIN_OFFSET || minutes > RTC_TZ_MAX_OFFSET) return;
    if (minutes == tz_load()) return;
    s_tz_offset_min = minutes;
    s_tz_loaded = true;

    nvs_handle_t h;
    if (nvs_open(RTC_TZ_NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_i32(h, RTC_TZ_NVS_KEY, (int32_t)minutes) == ESP_OK) nvs_commit(h);
        nvs_close(h);
    }
    const int abs_m = minutes < 0 ? -minutes : minutes;
    ESP_LOGI(TAG, "显示时区偏移已更新: UTC%c%d:%02d（%d 分钟），已存 NVS",
             minutes < 0 ? '-' : '+', abs_m / 60, abs_m % 60, minutes);
}
