/**
 * @file crid_time.c
 * @brief 全局时间基准（PCF8563 RTC + 浏览器授时 + 单调时钟）
 *
 * 用 esp_timer 的 64 位单调计数做基准，而不是 esp_log_timestamp()：
 * 后者是 uint32 毫秒，约 49.7 天回绕，长期挂机后时间会突然倒退十年。
 *
 * 绝对时间优先来源：
 *   1. 上电时 PCF8563 RTC 里的 UTC 时间（外接模块且曾授时写入过）；
 *   2. 网页上报的手机时间（打开网页时自动同步，每 10 分钟再校准一次），
 *      有 RTC 时同时写回 RTC，供下次上电使用。
 * 两条来源最终都折算成「相对单调时钟的偏移」，crid_time_epoch_ms() 只做加法。
 */

#include "crid_time.h"
#include "crid_rtc.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char *TAG = "CN_C-RID_TIME";

// 0 = 未校准。校准后 = 真实 epoch - 单调毫秒，靠两者相加还原绝对时间。
static int64_t s_epoch_offset_ms = 0;
static crid_time_src_t s_source = CRID_TIME_SRC_NONE;
static bool s_rtc_present = false;
static bool s_rtc_valid = false;

// 合理区间：2023-01-01 ~ 2100-01-01。浏览器刚开机/时区错乱时会给出
// 1970 附近或极远的数值，这种授时比不授时更糟（会把磁盘日志和报文的
// 时间一起带偏），直接拒绝。
#define CRID_TIME_MIN_MS 1672531200000ULL
#define CRID_TIME_MAX_MS 4102444800000ULL

static inline int64_t mono_ms(void) {
    return esp_timer_get_time() / 1000;
}

void crid_time_init(void) {
    esp_err_t err = crid_rtc_init();
    if (err == ESP_ERR_NOT_FOUND) {
        s_rtc_present = false;
        s_rtc_valid = false;
        ESP_LOGI(TAG, "未接 PCF8563 RTC，时间基准由网页授时提供");
        return;
    }
    if (err != ESP_OK) {
        s_rtc_present = false;
        s_rtc_valid = false;
        ESP_LOGW(TAG, "RTC 不可用（%s），时间基准由网页授时提供", esp_err_to_name(err));
        return;
    }

    s_rtc_present = true;

    uint64_t rtc_ms = 0;
    if (!crid_rtc_read_epoch_ms(&rtc_ms) || rtc_ms < CRID_TIME_MIN_MS || rtc_ms > CRID_TIME_MAX_MS) {
        s_rtc_valid = false;
        ESP_LOGW(TAG, "检测到 PCF8563，但时间无效（VL 置位/电池失效），等待网页授时写入");
        return;
    }

    s_rtc_valid = true;
    s_epoch_offset_ms = (int64_t)rtc_ms - mono_ms();
    s_source = CRID_TIME_SRC_RTC;
    ESP_LOGI(TAG, "已从 PCF8563 恢复系统时间: %llu ms（偏移 %lld ms，无需等网页授时）",
             (unsigned long long)rtc_ms, (long long)s_epoch_offset_ms);
}

bool crid_time_set_epoch_ms(uint64_t epoch_ms) {
    if (epoch_ms == 0) {
        s_epoch_offset_ms = 0;
        s_source = CRID_TIME_SRC_NONE;
        ESP_LOGW(TAG, "时间校准已清除，绝对时间字段将按「未知」发送（RTC 内时间保持不变）");
        return true;
    }

    if (epoch_ms < CRID_TIME_MIN_MS || epoch_ms > CRID_TIME_MAX_MS) {
        ESP_LOGW(TAG, "拒绝异常授时值 %llu ms", (unsigned long long)epoch_ms);
        return false;
    }

    s_epoch_offset_ms = (int64_t)epoch_ms - mono_ms();
    s_source = CRID_TIME_SRC_BROWSER;

    // 有 RTC 就把校准后的时间写回去：断掉主电源后由纽扣电池继续走时，
    // 下次上电可直接从 RTC 恢复。写失败不影响本次授时（系统时间已经生效）。
    if (s_rtc_present) {
        if (crid_rtc_write_epoch_ms(epoch_ms)) {
            s_rtc_valid = true;
            ESP_LOGI(TAG, "系统时间已校准并写入 PCF8563: %llu ms（偏移 %lld ms）",
                     (unsigned long long)epoch_ms, (long long)s_epoch_offset_ms);
        } else {
            ESP_LOGW(TAG, "系统时间已校准: %llu ms（偏移 %lld ms），但写入 PCF8563 失败",
                     (unsigned long long)epoch_ms, (long long)s_epoch_offset_ms);
        }
    } else {
        ESP_LOGI(TAG, "系统时间已校准: %llu ms（偏移 %lld ms）",
                 (unsigned long long)epoch_ms, (long long)s_epoch_offset_ms);
    }
    return true;
}

uint64_t crid_time_epoch_ms(void) {
    if (s_epoch_offset_ms == 0) return 0;
    int64_t v = mono_ms() + s_epoch_offset_ms;
    return (v > 0) ? (uint64_t)v : 0;
}

crid_time_src_t crid_time_source(void) {
    return s_source;
}

bool crid_time_rtc_present(void) {
    return s_rtc_present;
}

bool crid_time_rtc_valid(void) {
    return s_rtc_present && s_rtc_valid && crid_rtc_state() == CRID_RTC_STATE_OK;
}
