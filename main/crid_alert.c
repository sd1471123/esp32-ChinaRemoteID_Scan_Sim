/**
 * @file crid_alert.c
 * @brief 接收模式声光提示：蜂鸣器（普通 GPIO）+ 板载 WS2812 RGB（RMT）
 *
 * 驱动方式与双模固件保持一致：
 *   - 蜂鸣器：普通 GPIO 推挽输出，高电平响；每声 60 ms，之间停 60 ms。
 *   - LED：WS2812 类可寻址 RGB，RMT 20 MHz 产生单总线时序，GRB 顺序，MSB 在前。
 * 开关 / 针脚来自 cn_crid_config_t（buzzer_en / buzzer_pin / led_en / led_pin），
 * 网页保存后由 crid_alert_apply() 热应用，不需要重启。
 */
#include "crid_alert.h"

#include "driver/gpio.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <string.h>

static const char *TAG = "CN_C-RID_ALERT";

#define ALERT_STEP_MS 60u          /* 每声 / 每下亮灭时长 */
#define ALERT_LED_R   0
#define ALERT_LED_G   96           /* 绿色提示，亮度适中不刺眼 */
#define ALERT_LED_B   0

/* WS2812B 时序（20 MHz RMT，50 ns/tick，位周期 25 tick = 1.25 us） */
#define LED_RESOLUTION_HZ 20000000u
#define LED_T0H 8
#define LED_T0L 17
#define LED_T1H 16
#define LED_T1L 9

static SemaphoreHandle_t s_lock;     /* 保护外设状态与 RMT 通道生命周期 */
static QueueHandle_t     s_queue;    /* 待提示的声数（1~3） */
static bool              s_inited;

/* 当前实际生效的硬件状态（均在 s_lock 保护下读写） */
static int s_buzzer_pin = -1;        /* -1 = 未驱动蜂鸣器 */
static rmt_channel_handle_t s_led_ch;
static rmt_encoder_handle_t s_led_enc;
static int s_led_pin = -1;           /* -1 = 未驱动 LED */

int crid_alert_default_buzzer_pin(void) { return CRID_ALERT_DEFAULT_BUZZER_PIN; }
int crid_alert_default_led_pin(void) { return CRID_ALERT_DEFAULT_LED_PIN; }
int crid_alert_max_gpio(void) { return CRID_ALERT_MAX_GPIO; }

/* 与 crid_rtc.c 的 I2C 引脚保持一致（本工程主组件没有 board.h） */
#if defined(CONFIG_IDF_TARGET_ESP32S3)
#define ALERT_RTC_SDA_PIN 15
#define ALERT_RTC_SCL_PIN 16
#else
#define ALERT_RTC_SDA_PIN 3
#define ALERT_RTC_SCL_PIN 26
#endif

bool crid_alert_pin_usable(int gpio) {
    if (gpio < 0) return false;
#if defined(CONFIG_IDF_TARGET_ESP32C5)
    if (gpio > 28) return false;
    if (gpio == 2 || gpio == 15) return false;      // strapping / 排针未引出
    if (gpio == 11 || gpio == 12) return false;     // UART0（板载 USB-UART 桥）
    if (gpio == 13 || gpio == 14) return false;     // 原生 USB
    if (gpio >= 16 && gpio <= 22) return false;     // SPI Flash / PSRAM
    return true;
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
    if (gpio > 48) return false;
    if (gpio == 19 || gpio == 20) return false;     // 原生 USB
    if (gpio >= 26 && gpio <= 37) return false;     // SPI Flash / PSRAM（含八线 PSRAM）
    if (gpio == 45 || gpio == 46) return false;     // strapping
    return true;
#else
    return gpio <= CRID_ALERT_MAX_GPIO;
#endif
}

const char *crid_alert_pin_note(int role, int gpio) {
    const int def_buz = CRID_ALERT_DEFAULT_BUZZER_PIN;
    const int def_led = CRID_ALERT_DEFAULT_LED_PIN;
    if (gpio == (role ? def_led : def_buz)) return "板载默认";
    if (role == 0 && gpio == def_led) return "板载 WS2812";
    if (role == 1 && gpio == def_buz) return "板载蜂鸣器";
    if (gpio == ALERT_RTC_SDA_PIN || gpio == ALERT_RTC_SCL_PIN) return "RTC I2C 占用";
    if (gpio == CRID_ALERT_KEY_LEFT_PIN || gpio == CRID_ALERT_KEY_RIGHT_PIN) return "LEFT/RIGHT 键";
    return "";
}

bool crid_alert_boot_screen_keys(uint32_t window_ms) {
    const gpio_num_t kl = (gpio_num_t)CRID_ALERT_KEY_LEFT_PIN;
    const gpio_num_t kr = (gpio_num_t)CRID_ALERT_KEY_RIGHT_PIN;
    /* 面板按键低有效，按键未按时靠上拉保持高电平 */
    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << CRID_ALERT_KEY_LEFT_PIN) | (1ULL << CRID_ALERT_KEY_RIGHT_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    bool hit = false;
    if (gpio_config(&io) == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(30));   /* 等上拉稳定 */
        for (uint32_t t = 0; t <= window_ms; t += 20) {
            if (gpio_get_level(kl) == 0 || gpio_get_level(kr) == 0) {
                hit = true;
                break;
            }
            if (t == window_ms) break;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        gpio_reset_pin(kl);              /* 判定完释放，不长期占用按键引脚 */
        gpio_reset_pin(kr);
    }
    return hit;
}

/* ---- LED 底层（调用方必须持有 s_lock） ---- */

static bool led_hw_set(uint8_t r, uint8_t g, uint8_t b) {
    if (s_led_ch == NULL || s_led_enc == NULL) return false;
    /* WS2812 先绿后红再蓝，每字节 MSB 在前 */
    const uint8_t bytes[3] = {g, r, b};
    rmt_symbol_word_t symbols[24];
    unsigned n = 0;
    for (unsigned i = 0; i < 3; ++i) {
        for (int bit = 7; bit >= 0; --bit) {
            const bool one = (bytes[i] >> bit) & 1;
            symbols[n].level0 = 1;
            symbols[n].duration0 = one ? LED_T1H : LED_T0H;
            symbols[n].level1 = 0;
            symbols[n].duration1 = one ? LED_T1L : LED_T0L;
            ++n;
        }
    }
    const rmt_transmit_config_t transmit_config = {.loop_count = 0};
    if (rmt_transmit(s_led_ch, s_led_enc, symbols, sizeof(symbols), &transmit_config) != ESP_OK)
        return false;
    if (rmt_tx_wait_all_done(s_led_ch, 100) != ESP_OK) return false;
    /* 线保持低电平 >50 us 后 WS2812 才锁存，一个 tick 足够 */
    vTaskDelay(1);
    return true;
}

static void led_release_locked(void) {
    if (s_led_ch != NULL) {
        led_hw_set(0, 0, 0);
        rmt_tx_wait_all_done(s_led_ch, 100);
        rmt_disable(s_led_ch);
        rmt_del_channel(s_led_ch);
        s_led_ch = NULL;
    }
    if (s_led_enc != NULL) {
        rmt_del_encoder(s_led_enc);
        s_led_enc = NULL;
    }
    if (s_led_pin >= 0) {
        gpio_reset_pin((gpio_num_t)s_led_pin);
        s_led_pin = -1;
    }
}

static bool led_acquire_locked(int pin) {
    const rmt_tx_channel_config_t channel_config = {
        .gpio_num = pin,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = LED_RESOLUTION_HZ,
        .mem_block_symbols = 48,
        .trans_queue_depth = 2,
        .flags.invert_out = false,
        .flags.with_dma = false,
    };
    if (rmt_new_tx_channel(&channel_config, &s_led_ch) != ESP_OK) {
        ESP_LOGW(TAG, "LED GPIO%d: 没有可用的 RMT 通道", pin);
        s_led_ch = NULL;
        return false;
    }
    const rmt_copy_encoder_config_t encoder_config; /* 结构体本身为空 */
    if (rmt_new_copy_encoder(&encoder_config, &s_led_enc) != ESP_OK ||
        rmt_enable(s_led_ch) != ESP_OK) {
        ESP_LOGW(TAG, "LED GPIO%d: RMT 编码器初始化失败", pin);
        if (s_led_ch != NULL) {
            rmt_del_channel(s_led_ch);
            s_led_ch = NULL;
        }
        s_led_enc = NULL;
        return false;
    }
    s_led_pin = pin;
    led_hw_set(0, 0, 0);
    return true;
}

/* ---- 输出控制 ---- */

/* 调用方必须持有 s_lock */
static void outputs_set_locked(bool on) {
    if (s_buzzer_pin >= 0) gpio_set_level((gpio_num_t)s_buzzer_pin, on ? 1 : 0);
    if (s_led_ch != NULL) {
        led_hw_set(on ? ALERT_LED_R : 0, on ? ALERT_LED_G : 0, on ? ALERT_LED_B : 0);
    }
}

static void outputs_set(bool on) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    outputs_set_locked(on);
    xSemaphoreGive(s_lock);
}

static void alert_task(void *arg) {
    (void)arg;
    uint8_t n;
    for (;;) {
        if (xQueueReceive(s_queue, &n, portMAX_DELAY) != pdTRUE) continue;
        if (n < 1) n = 1;
        if (n > 3) n = 3;
        for (uint8_t i = 0; i < n; i++) {
            outputs_set(true);
            vTaskDelay(pdMS_TO_TICKS(ALERT_STEP_MS));
            outputs_set(false);
            vTaskDelay(pdMS_TO_TICKS(ALERT_STEP_MS));
        }
    }
}

void crid_alert_init(void) {
    if (s_inited) return;
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(4, sizeof(uint8_t));
    if (s_lock == NULL || s_queue == NULL) {
        ESP_LOGW(TAG, "声光提示初始化失败（内存不足）");
        if (s_lock) { vSemaphoreDelete(s_lock); s_lock = NULL; }
        if (s_queue) { vQueueDelete(s_queue); s_queue = NULL; }
        return;
    }
    if (xTaskCreate(alert_task, "crid_alert", 2048, NULL, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "创建声光提示任务失败");
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        vQueueDelete(s_queue);
        s_queue = NULL;
        return;
    }
    s_inited = true;
}

void crid_alert_apply(const cn_crid_config_t *cfg) {
    if (!s_inited || cfg == NULL) return;

    int  buz_pin = cfg->buzzer_pin;
    bool buz_en  = cfg->buzzer_en != 0;
    int  led_pin = cfg->led_pin;
    bool led_en  = cfg->led_en != 0;
    if (buz_pin < 0 || buz_pin > crid_alert_max_gpio()) buz_en = false;
    if (led_pin < 0 || led_pin > crid_alert_max_gpio()) led_en = false;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* 1. 停掉并释放旧外设 */
    if (s_buzzer_pin >= 0) {
        gpio_set_level((gpio_num_t)s_buzzer_pin, 0);
        gpio_reset_pin((gpio_num_t)s_buzzer_pin);
        s_buzzer_pin = -1;
    }
    led_release_locked();

    /* 2. 按新配置初始化 */
    if (buz_en) {
        const gpio_config_t io = {
            .pin_bit_mask = (1ULL << buz_pin),
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&io) == ESP_OK) {
            gpio_set_level((gpio_num_t)buz_pin, 0);
            s_buzzer_pin = buz_pin;
        } else {
            ESP_LOGW(TAG, "蜂鸣器 GPIO%d 配置失败", buz_pin);
        }
    }
    if (led_en) {
        if (!led_acquire_locked(led_pin)) {
            ESP_LOGW(TAG, "LED GPIO%d 初始化失败", led_pin);
        }
    }
    if (s_buzzer_pin >= 0) ESP_LOGI(TAG, "蜂鸣器提示: GPIO%d", s_buzzer_pin);
    else                   ESP_LOGI(TAG, "蜂鸣器提示: 关");
    if (s_led_ch != NULL)  ESP_LOGI(TAG, "LED 提示: GPIO%d (WS2812)", s_led_pin);
    else                   ESP_LOGI(TAG, "LED 提示: 关");

    xSemaphoreGive(s_lock);
}

void crid_alert_rx(int online) {
    if (!s_inited || online <= 0) return;
    uint8_t n = (online >= 3) ? 3 : (uint8_t)online;
    /* 队列满说明提示已经在排队，直接丢弃这一轮，不积压过期提示 */
    (void)xQueueSend(s_queue, &n, 0);
}

void crid_alert_all_off(void) {
    if (!s_inited) return;
    uint8_t drop;
    while (xQueueReceive(s_queue, &drop, 0) == pdTRUE) {}
    outputs_set(false);
}
