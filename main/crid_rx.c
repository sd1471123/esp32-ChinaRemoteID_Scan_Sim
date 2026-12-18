/**
 * @file crid_rx.c
 * @brief 接收模式模块实现
 *
 * 数据流: 混杂模式回调(WiFi 任务上下文，仅拷贝入队) -> 队列 -> 解析任务
 *         -> 更新航迹表 -> 网页 /api/rx 轮询快照
 *
 * 解析策略（与 main_rx/crid_parser.c 一致）:
 *   1. GB 46750-2025: [0xFF][ver][dlen][flags 3+N][content...]（IE 类型 0xF0）
 *   2. GB 42590/ASTM 打包: [counter][0xF1][size25][count][messages]
 *      交给 opendroneid 库 odid_message_process_pack() 解码
 */

#include "crid_rx.h"
#include "crid_config.h"
#include "crid_log.h"
#include "crid_alert.h"
#include "esp_wifi.h"
#include "esp_wifi_types.h"
#include "esp_log.h"
#include "opendroneid.h"
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

static const char *TAG = "CN_C-RID_RX";

/* ================================================================
 * 内部类型
 * ================================================================ */

// 队列消息（回调中拷贝的 RID vendor IE 数据）
typedef struct {
    uint8_t src_mac[6];
    int8_t  rssi;
    uint8_t channel;
    uint8_t vtype;          // 厂商 IE 类型字节（0x0D=ASTM/GB42590, 0xF0=GB46750）
    uint8_t data[192];      // vendor IE payload（OUI/Type 之后）
    uint8_t data_len;
} rx_msg_t;

// 内部航迹（含 opendroneid 解码状态）
typedef struct {
    bool     active;
    uint8_t  mac[6];
    uint32_t last_seen_ms;
    uint32_t first_seen_ms;
    int8_t   last_rssi;
    uint8_t  last_channel;
    uint8_t  protocol;
    uint32_t msg_count;
    // 轨迹持久化：降采样用（上次落盘时刻与位置）
    uint32_t last_log_ms;
    int32_t  last_log_lat_e7;
    int32_t  last_log_lon_e7;
    ODID_UAS_Data odid;             // GB42590/ASTM 解码目标
    // GB 46750 解码结果
    struct {
        bool valid;
        char unique_id[21];
        char realname_id[9];
        uint8_t ua_category;
        double lat, lon;
        float geo_alt, track, gspeed, vspeed;
        uint8_t status;
        // 飞手(遥控站)位置：位图数据项 006/007；位图未携带时保留上次值(sticky)
        bool op_valid;
        double op_lat, op_lon;
        float op_geo_alt;
        // 补全项：全部 21 个数据内容项
        uint8_t op_loc_type;        // 005 遥控站位置类型
        float   agl_alt;            // 011 相对高度（偏移 9000）
        float   baro_alt;           // 014 气压高度（编码同 013）
        bool    has_agl, has_baro, has_vspeed;  // 位图中是否携带
        uint8_t coord_sys;          // 016 坐标系
        uint8_t h_acc, v_acc, spd_acc;  // 017-019 精度枚举
        uint64_t ts_unix_ms;        // 020 报文时间戳（Unix 毫秒）
        uint8_t ts_acc;             // 021 时间戳精度
    } gb;
} rx_track_t;

/* ================================================================
 * 模块状态
 * ================================================================ */

#define RX_QUEUE_SIZE 16

static QueueHandle_t s_queue = NULL;
static TaskHandle_t  s_task = NULL;
static TaskHandle_t  s_alert_task = NULL;
static volatile bool s_running = false;

static rx_track_t s_tracks[CRID_RX_MAX_TRACKS];
static rx_track_t s_scratch;          // 解码暂存：成功后才写回航迹表

static volatile uint32_t s_total_packets = 0;
static volatile uint32_t s_rid_detect = 0;
static volatile uint32_t s_parse_ok = 0;
static volatile uint32_t s_q_overflow = 0;

/* ================================================================
 * GB 46750-2025 解码（移植自 main_rx/crid_parser.c，字节布局一致）
 * ================================================================ */

static inline uint16_t le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t le32u(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int32_t le32s(const uint8_t *p) {
    return (int32_t)le32u(p);
}

static inline float decode_alt_2byte(const uint8_t *p) {
    uint16_t raw = le16(p);
    if (raw == 0) return 0.0f;   // 未知
    return (raw / 2.0f) - 1000.0f;
}

/**
 * 按标识位图（3 字节，bit7->bit1 每字节顺序）解码数据内容到 gb 结构
 * @return 解析成功的数据项数量
 */
static int decode_gb46750_content(rx_track_t *t,
                                  const uint8_t *flags,
                                  const uint8_t *content, uint8_t content_len) {
    int offset = 0, items = 0;
    t->gb.valid = false;

    for (int byte_idx = 0; byte_idx < 3; byte_idx++) {
        uint8_t flag = flags[byte_idx];
        for (int bit = 7; bit >= 1; bit--) {
            if (!(flag & (1 << bit))) continue;
            if (offset >= content_len) return items;

            if (byte_idx == 0) {
                switch (bit) {
                    case 7:   // 001 唯一产品识别码 20B
                        if (offset + 20 > content_len) return items;
                        memcpy(t->gb.unique_id, &content[offset], 20);
                        t->gb.unique_id[20] = '\0';
                        offset += 20;
                        break;
                    case 6:   // 002 实名登记标志 8B
                        if (offset + 8 > content_len) return items;
                        memcpy(t->gb.realname_id, &content[offset], 8);
                        t->gb.realname_id[8] = '\0';
                        offset += 8;
                        break;
                    case 5:   // 003 UA 类型 1B（预留项：跳过，不再中断后续解析）
                        offset += 1;
                        break;
                    case 4:   // 004 无人机分类 1B
                        t->gb.ua_category = content[offset];
                        offset += 1;
                        break;
                    case 3:   // 005 遥控站位置类型 1B
                        t->gb.op_loc_type = content[offset] & 0x03;
                        offset += 1;
                        break;
                    case 2:   // 006 遥控站位置 8B（经度|纬度，小端，FFFFFFFF=未知）
                        if (offset + 8 > content_len) return items;
                        {
                            uint32_t rlon = le32u(&content[offset]);
                            uint32_t rlat = le32u(&content[offset + 4]);
                            t->gb.op_lon = (rlon == 0xFFFFFFFF) ? 0.0 : (int32_t)rlon / 1e7;
                            t->gb.op_lat = (rlat == 0xFFFFFFFF) ? 0.0 : (int32_t)rlat / 1e7;
                            if (rlon != 0xFFFFFFFF && rlat != 0xFFFFFFFF &&
                                !(t->gb.op_lat == 0 && t->gb.op_lon == 0)) {
                                t->gb.op_valid = true;   // 未知时保持 sticky
                            }
                        }
                        offset += 8;
                        break;
                    case 1:   // 007 遥控站高度 2B
                        t->gb.op_geo_alt = decode_alt_2byte(&content[offset]);
                        offset += 2;
                        break;
                    default: return items;
                }
            } else if (byte_idx == 1) {
                switch (bit) {
                    case 7:   // 008 无人机位置 8B（经度|纬度，FFFFFFFF=未知）
                        if (offset + 8 > content_len) return items;
                        {
                            uint32_t rlon = le32u(&content[offset]);
                            uint32_t rlat = le32u(&content[offset + 4]);
                            if (rlon != 0xFFFFFFFF && rlat != 0xFFFFFFFF) {
                                t->gb.lon = (int32_t)rlon / 1e7;
                                t->gb.lat = (int32_t)rlat / 1e7;
                            }
                        }
                        offset += 8;
                        break;
                    case 6:   // 009 航迹角 2B x0.1°
                        if (offset + 2 > content_len) return items;
                        {
                            uint16_t raw = le16(&content[offset]);
                            t->gb.track = (raw != 0xFFFF) ? raw / 10.0f : 0.0f;
                        }
                        offset += 2;
                        break;
                    case 5:   // 010 地速 2B x0.1m/s
                        if (offset + 2 > content_len) return items;
                        {
                            uint16_t raw = le16(&content[offset]);
                            t->gb.gspeed = (raw != 0xFFFF) ? raw / 10.0f : 0.0f;
                        }
                        offset += 2;
                        break;
                    case 4:   // 011 相对高度 2B（偏移 9000：(raw/2)-9000，0=未知）
                        if (offset + 2 > content_len) return items;
                        {
                            uint16_t raw = le16(&content[offset]);
                            if (raw != 0) {
                                t->gb.agl_alt = (raw / 2.0f) - 9000.0f;
                                t->gb.has_agl = true;
                            }
                        }
                        offset += 2;
                        break;
                    case 3:   // 012 垂直速度 1B（bit8=符号，低7位 |v|x2，0xFF=未知）
                        if (offset + 1 > content_len) return items;
                        {
                            uint8_t raw = content[offset];
                            if (raw != 0xFF) {
                                float mag = (raw & 0x7F) / 2.0f;
                                t->gb.vspeed = (raw & 0x80) ? -mag : mag;
                                t->gb.has_vspeed = true;
                            }
                        }
                        offset += 1;
                        break;
                    case 2:   // 013 大地高度 2B
                        if (offset + 2 > content_len) return items;
                        t->gb.geo_alt = decode_alt_2byte(&content[offset]);
                        offset += 2;
                        break;
                    case 1:   // 014 气压高度 2B（编码同 013）
                        if (offset + 2 > content_len) return items;
                        {
                            uint16_t raw = le16(&content[offset]);
                            if (raw != 0) {
                                t->gb.baro_alt = (raw / 2.0f) - 1000.0f;
                                t->gb.has_baro = true;
                            }
                        }
                        offset += 2;
                        break;
                    default: return items;
                }
            } else {   // byte_idx == 2
                switch (bit) {
                    case 7:   // 015 运行状态 1B
                        t->gb.status = content[offset];
                        offset += 1;
                        break;
                    case 6:   // 016 坐标系 1B（0=WGS-84）
                        t->gb.coord_sys = content[offset] & 0x0F;
                        offset += 1;
                        break;
                    case 5:   // 017 水平精度 1B（枚举同 ASTM）
                        t->gb.h_acc = content[offset] & 0x0F;
                        offset += 1;
                        break;
                    case 4:   // 018 垂直精度 1B
                        t->gb.v_acc = content[offset] & 0x0F;
                        offset += 1;
                        break;
                    case 3:   // 019 速度精度 1B
                        t->gb.spd_acc = content[offset] & 0x0F;
                        offset += 1;
                        break;
                    case 2:   // 020 时间戳 6B 小端 Unix 毫秒
                        if (offset + 6 > content_len) return items;
                        {
                            uint64_t ms = 0;
                            for (int k = 0; k < 6; k++) {
                                ms |= ((uint64_t)content[offset + k]) << (k * 8);
                            }
                            t->gb.ts_unix_ms = ms;
                        }
                        offset += 6;
                        break;
                    case 1:   // 021 时间戳精度 1B
                        t->gb.ts_acc = content[offset] & 0x0F;
                        offset += 1;
                        break;
                    default: return items;
                }
            }
            items++;
        }
    }

    t->gb.valid = true;
    return items;
}

/* ================================================================
 * GB 42590 / ASTM 打包报文解码（opendroneid 库）
 * ================================================================ */

static bool decode_packed(rx_track_t *t, const uint8_t *data, uint8_t len) {
    // data = [counter][0xF1][SingleMsgSize=25][MsgCount][messages...]
    if (len < 4) return false;
    uint8_t msg_size = data[2];
    uint8_t msg_count = data[3];
    if (msg_size != ODID_MESSAGE_SIZE || msg_count < 1 || msg_count > ODID_PACK_MAX_MESSAGES) {
        return false;
    }
    uint8_t body = len - 4;
    if (body < (uint8_t)(msg_count * ODID_MESSAGE_SIZE)) return false;

    // 构造 ODID_MessagePack_encoded 头部交给库解码
    uint8_t tmp[3 + ODID_PACK_MAX_MESSAGES * ODID_MESSAGE_SIZE];
    tmp[0] = (ODID_MESSAGETYPE_PACKED << 4) | 0x01;   // 0xF1
    tmp[1] = ODID_MESSAGE_SIZE;
    tmp[2] = msg_count;
    memcpy(&tmp[3], &data[4], msg_count * ODID_MESSAGE_SIZE);

    int ret = odid_message_process_pack(&t->odid, tmp,
                                        3 + msg_count * ODID_MESSAGE_SIZE);
    return ret > 0;
}

/* ================================================================
 * 轨迹持久化：5 秒 或 位移超过 30 m 才落盘一条
 *
 * 原始广播 1-2 Hz，全存会把 4 MB 分区写穿；降采样后单目标每小时约 700 条
 * （4 MB 约 6.5 万条：单目标可存 90 小时，五个目标同时约 18 小时）。
 * 位置变化触发是为了让高速飞行时的航迹不至于被 5 秒拉成折线。
 * ================================================================ */

#define LOG_MIN_MS        5000
#define LOG_MIN_MOVE_E7   270000L      // 30 m ≈ 2.7e5 × 1e-7 度

static inline int16_t clamp_i16(long v, int16_t lo, int16_t hi) {
    if (v < (long)lo) return lo;
    if (v > (long)hi) return hi;
    return (int16_t)v;
}

static void maybe_log(rx_track_t *t) {
    if (!crid_log_ready()) return;

    double  lat = 0, lon = 0;
    float   alt = 0, agl = 0, spd_h = 0, spd_v = 0, trk = 0;
    uint8_t ua = 0, st = 0;
    bool    agl_ok = false, has = false;
    char    uid[sizeof(((crid_log_rec_t *)0)->uid)] = { 0 };

    if (t->protocol == RX_PROTO_GB46750 && t->gb.valid) {
        lat    = t->gb.lat;
        lon    = t->gb.lon;
        alt    = t->gb.geo_alt;
        agl    = t->gb.agl_alt;
        agl_ok = t->gb.has_agl;
        spd_h  = t->gb.gspeed;
        spd_v  = t->gb.vspeed;
        trk    = t->gb.track;
        ua     = t->gb.ua_category;
        st     = t->gb.status;
        strncpy(uid, t->gb.unique_id, sizeof(uid) - 1);
        has    = (lat != 0.0 || lon != 0.0);
    } else if (t->protocol == RX_PROTO_GB42590 && t->odid.LocationValid) {
        lat    = t->odid.Location.Latitude;
        lon    = t->odid.Location.Longitude;
        alt    = t->odid.Location.AltitudeGeo;
        agl    = t->odid.Location.Height;
        agl_ok = (agl > -999.0f);
        spd_h  = t->odid.Location.SpeedHorizontal;
        spd_v  = t->odid.Location.SpeedVertical;
        trk    = t->odid.Location.Direction;
        st     = (uint8_t)t->odid.Location.Status;
        if (t->odid.BasicIDValid[0]) {
            strncpy(uid, t->odid.BasicID[0].UASID, sizeof(uid) - 1);
            ua = (uint8_t)t->odid.BasicID[0].UAType;
        }
        has    = (lat != 0.0 || lon != 0.0);
    }
    if (!has) return;

    int32_t lat_e7 = (int32_t)(lat >= 0 ? lat * 1e7 + 0.5 : lat * 1e7 - 0.5);
    int32_t lon_e7 = (int32_t)(lon >= 0 ? lon * 1e7 + 0.5 : lon * 1e7 - 0.5);

    uint32_t now = esp_log_timestamp();
    bool due = (t->last_log_ms == 0) || (now - t->last_log_ms >= LOG_MIN_MS);
    if (!due) {
        int64_t dlat = (int64_t)lat_e7 - t->last_log_lat_e7;
        int64_t dlon = (int64_t)lon_e7 - t->last_log_lon_e7;
        if (dlat * dlat + dlon * dlon >= (int64_t)LOG_MIN_MOVE_E7 * LOG_MIN_MOVE_E7) {
            due = true;
        }
    }
    if (!due) return;

    float trk_n = trk;
    while (trk_n < 0.0f)     trk_n += 360.0f;
    while (trk_n >= 360.0f)  trk_n -= 360.0f;

    crid_log_rec_t r;
    memset(&r, 0, sizeof(r));
    memcpy(r.mac, t->mac, 6);
    memcpy(r.uid, uid, sizeof(r.uid));
    r.lat_e7    = lat_e7;
    r.lon_e7    = lon_e7;
    r.alt_m     = clamp_i16((long)(alt >= 0 ? alt + 0.5f : alt - 0.5f), -1000, 32000);
    r.spd_h_dms = clamp_i16((long)(spd_h * 10.0f), 0, 32000);
    r.spd_v_dms = clamp_i16((long)(spd_v * 10.0f), -32000, 32000);
    r.trk_ddeg  = (uint16_t)(trk_n * 10.0f + 0.5f);
    if (r.trk_ddeg > 3599) r.trk_ddeg = 3599;
    if (agl_ok) {
        r.agl_m = clamp_i16((long)(agl >= 0 ? agl + 0.5f : agl - 0.5f), -1000, 32000);
        r.flags |= CRID_LOG_F_AGL;
    }
    if (spd_v != 0.0f) r.flags |= CRID_LOG_F_VSPD;
    r.ua_type = ua;
    r.status  = st;
    r.proto   = t->protocol;
    r.rssi    = t->last_rssi;
    r.flags  |= CRID_LOG_F_FIX;

    // 设备没对时（手机没打开配置页）就记 0，界面按上电计时显示
    time_t sec = time(NULL);
    r.t_unix  = (sec > 1767225600) ? (uint32_t)sec : 0;   // 2026-01-01 之后才算有效
    r.tick_ms = now;

    crid_log_append(&r);
    t->last_log_ms     = now;
    t->last_log_lat_e7 = lat_e7;
    t->last_log_lon_e7 = lon_e7;
}

/* ================================================================
 * 解析任务：出队 -> 定位航迹 -> 解码 -> 更新
 * ================================================================ */

static rx_track_t *find_track(const uint8_t *mac) {
    for (int i = 0; i < CRID_RX_MAX_TRACKS; i++) {
        if (s_tracks[i].active && memcmp(s_tracks[i].mac, mac, 6) == 0) {
            return &s_tracks[i];
        }
    }
    return NULL;
}

/* 只有解码成功的报文才允许建表项。
 * 旧实现是"先按 MAC 建槽、再解码"，于是任何带 RID OUI 却解不出内容的帧也会长期
 * 占着一个槽；它的 last_seen 被一直刷新，30 分钟回收永远轮不到它。跑一段时间后
 * 槽位被这类 MAC 占满，真正的无人机就再也进不来（表现为"开机一阵后什么都搜不到"）。
 * 表满时优先顶掉最久没信号的离线项，在线目标一律不动。 */
static rx_track_t *alloc_track(const uint8_t *mac) {
    rx_track_t *slot = NULL;
    for (int i = 0; i < CRID_RX_MAX_TRACKS; i++) {
        if (!s_tracks[i].active) {
            slot = &s_tracks[i];
            break;
        }
    }
    if (slot == NULL) {
        uint32_t now = esp_log_timestamp();
        uint32_t oldest = 0;
        for (int i = 0; i < CRID_RX_MAX_TRACKS; i++) {
            rx_track_t *t = &s_tracks[i];
            if (!t->active) continue;
            uint32_t age = now - t->last_seen_ms;
            if (age <= 10000) continue;              // 在线目标不抢占
            if (slot == NULL || age > oldest) {
                slot   = t;
                oldest = age;
            }
        }
    }
    if (slot == NULL) return NULL;
    memset(slot, 0, sizeof(*slot));
    memcpy(slot->mac, mac, 6);
    slot->active        = true;
    slot->first_seen_ms = esp_log_timestamp();
    odid_initUasData(&slot->odid);
    return slot;
}

/* ================================================================
 * 声光提示任务：跟随刷新节奏（1 秒，与网页 /api/rx 轮询一致）。
 * 只有这一轮真的解码到新报文才提示，按最近 2 秒内仍在刷新的目标数响 1 / 2 / 3 声
 * （LED 同步闪 1 / 2 / 3 下，>=3 统一 3 声）；无人机停发后没有新报文，提示随之停止。
 * 蜂鸣器 / LED 的开关与针脚由 crid_alert 模块按网页配置统一处理。
 * ================================================================ */
static void rx_alert_task(void *pv) {
    (void)pv;
    uint32_t last_ok = s_parse_ok;
    while (s_running) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!s_running) break;

        /* 解码计数没变：这一轮没有新报文，不算刷新，不提示 */
        uint32_t ok = s_parse_ok;
        if (ok == last_ok) continue;
        last_ok = ok;

        int online = 0;
        uint32_t now = esp_log_timestamp();
        for (int i = 0; i < CRID_RX_MAX_TRACKS; i++) {
            rx_track_t *t = &s_tracks[i];
            if (t->active && (now - t->last_seen_ms) <= 2000) online++;
        }
        if (online > 0) crid_alert_rx(online);   // 没有在线目标不提示
    }
    s_alert_task = NULL;
    vTaskDelete(NULL);
}

static void rx_parse_task(void *pv) {
    rx_msg_t msg;
    while (s_running) {
        if (xQueueReceive(s_queue, &msg, pdMS_TO_TICKS(500)) != pdTRUE) {
            continue;
        }

        // 先解码、后建表：解不出来的帧不再占航迹槽位（见 alloc_track 的注释）。
        // 解码结果统一落在 s_scratch，成功后才写回航迹表——这样半截解析不会把
        // 已经收到的数据擦掉，GB46750 的"位图缺项保留上次值"也仍然成立。
        rx_track_t *t = find_track(msg.src_mac);
        if (t != NULL) {
            s_scratch.gb       = t->gb;
            s_scratch.odid     = t->odid;
            s_scratch.protocol = t->protocol;
        } else {
            memset(&s_scratch, 0, sizeof(s_scratch));
            odid_initUasData(&s_scratch.odid);
        }
        rx_track_t *dst = &s_scratch;

        bool ok = false;
        // 策略 1: GB 46750-2025
        // 报文 = [0xFF 数据类型][版本号][数据长度][数据标识 3+N][内容]
        // 正常路径由 IE 类型 0xF0 直接给出起点 0xFF；为兼容早期固件
        // （0x0D + 计数器 + 0xFF 的旧布局），这里允许在第一个字节之后再找一次。
        int gb_off = -1;
        if (msg.data_len >= 4 && msg.data[0] == 0xFF) gb_off = 0;
        else if (msg.data_len >= 5 && msg.data[1] == 0xFF) gb_off = 1;
        if (gb_off >= 0) {
            uint8_t ver   = msg.data[gb_off + 1];
            uint8_t major = (ver >> 5) & 0x07;              // 高 3 位固定 001
            uint8_t dlen  = msg.data[gb_off + 2];
            int     fpos  = gb_off + 3;
            int     nflags = 0;
            // 数据标识：bit0 为扩展标志位，1 表示下一字节仍属标识字段
            while (fpos + nflags < msg.data_len && nflags < 8) {
                nflags++;
                if ((msg.data[fpos + nflags - 1] & 0x01) == 0) break;
            }
            int coff = fpos + nflags;
            if (major == 0x1 && dlen >= 1 && nflags >= 1 &&
                coff + dlen <= msg.data_len) {
                int items = decode_gb46750_content(dst, &msg.data[fpos],
                                                   &msg.data[coff], dlen);
                if (items > 0) {
                    dst->protocol = RX_PROTO_GB46750;
                    ok = true;
                }
            }
        }
        // 策略 2: GB 42590 / ASTM 打包（payload = [计数器][MessagePack 0xF1...]）
        if (!ok && msg.data_len >= 5 && msg.data[1] == 0xF1) {
            if (decode_packed(dst, msg.data, msg.data_len)) {
                dst->protocol = RX_PROTO_GB42590;
                ok = true;
            }
        }

        if (!ok) continue;      // 坏帧直接丢：不建槽、不刷新时效、也不动已有数据

        if (t == NULL) {
            t = alloc_track(msg.src_mac);
            if (t == NULL) continue;      // 槽位确实占满（全是在线目标）
        }
        t->gb       = s_scratch.gb;
        t->odid     = s_scratch.odid;
        t->protocol = s_scratch.protocol;

        t->last_seen_ms = esp_log_timestamp();
        t->last_rssi    = msg.rssi;
        t->last_channel = msg.channel;
        t->msg_count++;

        s_parse_ok++;
        maybe_log(t);   // 轨迹持久化（内部已按 5 秒 / 30 米降采样）
    }
    vTaskDelete(NULL);
}

/* ================================================================
 * 混杂模式回调（WiFi 任务上下文：只做过滤与拷贝，尽快返回）
 * ================================================================ */

static inline bool is_rid_oui(uint8_t o0, uint8_t o1, uint8_t o2) {
    return (o0 == CRID_OUI_0 && o1 == CRID_OUI_1 && o2 == CRID_OUI_2);
}

static void rx_sniffer_cb(void *buf, wifi_promiscuous_pkt_type_t type) {
    s_total_packets++;
    if (type != WIFI_PKT_MGMT) return;

    wifi_promiscuous_pkt_t *pkt = (wifi_promiscuous_pkt_t *)buf;
    if (pkt->rx_ctrl.sig_len <= 24) return;

    const uint8_t *pl = pkt->payload;
    uint8_t frame_ctrl_l = pl[0];
    uint8_t subtype = (frame_ctrl_l & 0xF0) >> 4;
    if ((frame_ctrl_l & 0x0C) != 0) return;              // 仅管理帧
    if (subtype != 8 && subtype != 5) return;            // 仅 Beacon / Probe Response

    // 遍历信息元素（24 字节 MAC 头之后）
    uint16_t frame_len = pkt->rx_ctrl.sig_len;
    uint16_t off = 24;
    while (off + 2 <= frame_len) {
        uint8_t ie_id = pl[off];
        uint8_t ie_len = pl[off + 1];
        if (off + 2 + (uint16_t)ie_len > frame_len) break;

        if (ie_id == 221 && ie_len >= 8) {               // Vendor Specific
            const uint8_t *v = &pl[off + 2];
            if (is_rid_oui(v[0], v[1], v[2]) &&
                (v[3] == CRID_VENDOR_TYPE || v[3] == CRID_VENDOR_TYPE_GB46750)) {
                s_rid_detect++;
                rx_msg_t m;
                memset(&m, 0, sizeof(m));
                memcpy(m.src_mac, &pl[10], 6);           // addr2 = 发送方 MAC
                m.rssi = pkt->rx_ctrl.rssi;
                m.channel = pkt->rx_ctrl.channel;
                m.vtype = v[3];
                uint8_t payload = ie_len - 4;            // 去掉 OUI(3)+Type(1)
                if (payload > sizeof(m.data)) payload = sizeof(m.data);
                memcpy(m.data, &v[4], payload);
                m.data_len = payload;
                if (xQueueSend(s_queue, &m, 0) != pdTRUE) s_q_overflow++;
            }
        }
        off += 2 + ie_len;
    }
}

/* ================================================================
 * 公开接口
 * ================================================================ */

esp_err_t crid_rx_start(uint8_t listen_channel) {
    if (s_running) return ESP_OK;

    s_queue = xQueueCreate(RX_QUEUE_SIZE, sizeof(rx_msg_t));
    if (s_queue == NULL) return ESP_ERR_NO_MEM;

    esp_wifi_set_promiscuous_rx_cb(rx_sniffer_cb);
    wifi_promiscuous_filter_t filter = {
        .filter_mask = WIFI_PROMIS_FILTER_MASK_MGMT
    };
    esp_wifi_set_promiscuous_filter(&filter);

    esp_err_t ret = esp_wifi_set_channel(listen_channel, WIFI_SECOND_CHAN_NONE);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "set channel %u failed: %s (AP 模式下跟随热点信道)",
                 listen_channel, esp_err_to_name(ret));
    }

    ret = esp_wifi_set_promiscuous(true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "promiscuous failed: %s", esp_err_to_name(ret));
        vQueueDelete(s_queue);
        s_queue = NULL;
        return ret;
    }

    s_running = true;
    memset(s_tracks, 0, sizeof(s_tracks));

    if (xTaskCreate(rx_parse_task, "crid_rx", 6144, NULL, 4, &s_task) != pdPASS) {
        s_running = false;
        esp_wifi_set_promiscuous(false);
        vQueueDelete(s_queue);
        s_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    // 声光提示任务：跟随 1 秒刷新，有新报文才按在线无人机数量响 1/2/3 声
    if (xTaskCreate(rx_alert_task, "crid_rx_alert", 2048, NULL, 4, &s_alert_task) != pdPASS) {
        ESP_LOGW(TAG, "创建声光提示任务失败，接收提示不可用");
        s_alert_task = NULL;
    }

    ESP_LOGI(TAG, "接收模式启动: 监听信道 %u", listen_channel);
    return ESP_OK;
}

void crid_rx_stop(void) {
    if (!s_running) return;
    s_running = false;
    esp_wifi_set_promiscuous(false);

    // 等解析任务与声光提示任务自行退出（最多 1s）
    for (int i = 0; i < 20 && (s_task != NULL || s_alert_task != NULL); i++) {
        if ((s_task == NULL || eTaskGetState(s_task) == eDeleted || eTaskGetState(s_task) == eInvalid) &&
            (s_alert_task == NULL || eTaskGetState(s_alert_task) == eDeleted || eTaskGetState(s_alert_task) == eInvalid)) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    s_task = NULL;
    s_alert_task = NULL;
    crid_alert_all_off();   // 停掉正在响的提示音并熄灯

    if (s_queue) {
        vQueueDelete(s_queue);
        s_queue = NULL;
    }
    memset(s_tracks, 0, sizeof(s_tracks));
    ESP_LOGI(TAG, "接收模式已停止");
}

int crid_rx_get_tracks(crid_rx_track_t *out) {
    if (out == NULL) return 0;
    int n = 0;
    uint32_t now = esp_log_timestamp();
    for (int i = 0; i < CRID_RX_MAX_TRACKS; i++) {
        rx_track_t *t = &s_tracks[i];
        if (!t->active) continue;
        if (now - t->last_seen_ms > 1800000) {  // 30 分钟无信号才从航迹表移除，
            t->active = false;                  // 在此之前继续下发供网页展示「已离线」
            continue;
        }
        crid_rx_track_t *o = &out[n++];
        memset(o, 0, sizeof(*o));
        o->active = (now - t->last_seen_ms <= 10000);   // 10 秒内有信号视为在线
        memcpy(o->mac, t->mac, 6);
        o->rssi = t->last_rssi;
        o->channel = t->last_channel;
        o->protocol = t->protocol;
        o->msg_count = t->msg_count;
        o->last_seen_ms = t->last_seen_ms;
        o->first_seen_ms = t->first_seen_ms;

        if (t->protocol == RX_PROTO_GB46750 && t->gb.valid) {
            strncpy(o->uas_id, t->gb.unique_id, sizeof(o->uas_id) - 1);
            strncpy(o->realname_id, t->gb.realname_id, sizeof(o->realname_id) - 1);
            o->ua_type = t->gb.ua_category;
            o->latitude = t->gb.lat;
            o->longitude = t->gb.lon;
            o->altitude_geo = t->gb.geo_alt;
            o->speed_horizontal = t->gb.gspeed;
            o->speed_vertical = t->gb.vspeed;
            o->direction = t->gb.track;
            o->status = t->gb.status;
            if (t->gb.op_valid) {
                o->has_op_loc = true;
                o->op_latitude = t->gb.op_lat;
                o->op_longitude = t->gb.op_lon;
                o->op_altitude_geo = t->gb.op_geo_alt;
            }
            // 补全项：005/011/014/016-021
            o->has_op_loc_type = true;
            o->op_loc_type = t->gb.op_loc_type;
            if (t->gb.has_agl) {
                o->has_agl = true;
                o->altitude_agl = t->gb.agl_alt;
            }
            if (t->gb.has_baro) {
                o->has_baro = true;
                o->altitude_baro = t->gb.baro_alt;
            }
            o->has_coord = true;
            o->coord_sys = t->gb.coord_sys;
            o->has_acc = true;
            o->h_acc = t->gb.h_acc;
            o->v_acc = t->gb.v_acc;
            o->spd_acc = t->gb.spd_acc;
            o->has_ts = true;
            o->ts_unix_ms = t->gb.ts_unix_ms;
            o->ts_acc = t->gb.ts_acc;
        } else {
            // GB42590 / ASTM: 从 opendroneid 数据提取
            if (t->odid.BasicIDValid[0]) {
                strncpy(o->uas_id, t->odid.BasicID[0].UASID, sizeof(o->uas_id) - 1);
                o->ua_type = (uint8_t)t->odid.BasicID[0].UAType;
            }
            if (t->odid.BasicIDValid[1]) {
                strncpy(o->uas_id2, t->odid.BasicID[1].UASID, sizeof(o->uas_id2) - 1);
            }
            if (t->odid.SelfIDValid) {
                strncpy(o->drone_name, t->odid.SelfID.Desc, sizeof(o->drone_name) - 1);
            }
            if (t->odid.OperatorIDValid) {
                strncpy(o->operator_id, t->odid.OperatorID.OperatorId,
                        sizeof(o->operator_id) - 1);
            }
            if (t->odid.LocationValid) {
                o->latitude = t->odid.Location.Latitude;
                o->longitude = t->odid.Location.Longitude;
                o->altitude_geo = t->odid.Location.AltitudeGeo;
                o->speed_horizontal = t->odid.Location.SpeedHorizontal;
                o->speed_vertical = t->odid.Location.SpeedVertical;
                o->direction = t->odid.Location.Direction;
                o->status = (uint8_t)t->odid.Location.Status;
                // 补全项：气压高度 / 相对高度 / 精度 / 相对时间戳
                if (t->odid.Location.AltitudeBaro > -999.0f) {
                    o->has_baro = true;
                    o->altitude_baro = t->odid.Location.AltitudeBaro;
                }
                if (t->odid.Location.Height > -999.0f) {
                    o->has_agl = true;
                    o->altitude_agl = t->odid.Location.Height;
                    o->agl_type = (uint8_t)t->odid.Location.HeightType;
                }
                o->has_acc = true;
                o->h_acc = (uint8_t)t->odid.Location.HorizAccuracy;
                o->v_acc = (uint8_t)t->odid.Location.VertAccuracy;
                o->spd_acc = (uint8_t)t->odid.Location.SpeedAccuracy;
                o->has_ts_rel = true;
                o->ts_rel_10s = (uint32_t)t->odid.Location.TimeStamp;
            }
            // 飞手位置在 System 报文中（广播可选，多数消费机不携带）
            // 注：System 报文无独立遥控站高度字段，op_altitude_geo 置 0
            if (t->odid.SystemValid &&
                !(t->odid.System.OperatorLatitude == 0 &&
                  t->odid.System.OperatorLongitude == 0)) {
                o->has_op_loc = true;
                o->op_latitude = t->odid.System.OperatorLatitude;
                o->op_longitude = t->odid.System.OperatorLongitude;
            }
        }
    }
    return n;
}

void crid_rx_get_stats(uint32_t *total_packets, uint32_t *rid_detections,
                       uint32_t *parse_ok, uint32_t *queue_overflows) {
    if (total_packets)  *total_packets  = s_total_packets;
    if (rid_detections) *rid_detections = s_rid_detect;
    if (parse_ok)       *parse_ok       = s_parse_ok;
    if (queue_overflows)*queue_overflows= s_q_overflow;
}
