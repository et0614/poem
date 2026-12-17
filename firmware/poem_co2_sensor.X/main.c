/*
 * AVR128DB32 による CO2 濃度計子機 (PoEM 用 OSL v2 子機)。
 * SCD43 (Sensirion) を TWI1 マスタで読み取り、OSL 共通レジスタ v2 で
 * TWI0 スレーブとして親機に提供する。共通部は ../osl_common/osl_slave.c。
 *
 * ch0 = CO2 濃度 [ppm]    (BACnet unit 96)
 * ch1 = 温度 [°C]         (BACnet unit 62、参考値)
 * ch2 = 相対湿度 [%RH]    (BACnet unit 29、参考値)
 *
 * SCD43 は連続測定モード (5 秒ごと) で動かす。結果が出たら読み、そのまま公開する
 * (5 秒に 1 回の値なので、ほかの子機のような移動平均は取らない)。
 * 温度と湿度はセンサの中の値で、センサ自身や基板の発熱の影響を受ける。気温・湿度の
 * 計測には温湿度センサを使い、ここの値は参考にとどめる (補助のチャネルにする)。
 *
 * ユーザー領域 (0x1000〜) に線形補正係数 (CO2・温度・湿度の a, b) を置き、
 * corrected = a * raw + b で補正する。
 *
 * LED (接続確認用) は識別コマンドで 2 Hz で点滅させる (PoEM Link の識別と同じ速さ)。
 * 工場リセットのスイッチは持たない。上位機器からアドレス・名前・ユーザー領域を書き換えて戻す。
 */

// <editor-fold defaultstate="collapsed" desc="include">

#include "mcc_generated_files/system/system.h"
#include "mcc_generated_files/system/pins.h"
#include "mcc_generated_files/timer/rtc.h"
#include "mcc_generated_files/timer/delay.h"
#include "mcc_generated_files/i2c_host/twi1.h"

#include "scd4x.h"
#include "osl_slave.h"

#include <util/atomic.h>
#include <avr/sleep.h>
#include <avr/wdt.h>

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="定数">

// ファームウェアの版
#define FW_MAJOR            2
#define FW_MINOR            0
#define FW_PATCH            0

// model_id (仕様 §6.1)
#define MODEL_CO2_SCD43     0x0401

// ===== 周期 ================================================================
// 125 ms ごとに OSL_Tick と識別の点滅を進める (ほかの子機と同じ)。
// センサには 1 秒ごとに結果が出たかを問い合わせる。結果は 5 秒ごとに出るので、
// 公開までの遅れは最大 1 秒。
#define TICK_MS             125
#define TICKS_PER_SEC       (1000 / TICK_MS)
#define RTC_PERIOD_TICK     (4095)  // 32768 / TICKS_PER_SEC - 1

// 結果がこの秒数出なければ、センサの異常とみなして連続測定を開始し直す。
// 結果は 5 秒ごとなので、2 回続けて出なかったら (= 12 秒) とする。
// センサだけが電源瞬断などで再起動すると、停止状態に戻って結果を出さなくなる。
// 開始コマンドを送り直さない限り復帰しない。
#define SENSOR_TIMEOUT_SEC  (12)

// 識別の点滅: 2 周期 (250 ms) ごとに点灯と消灯を入れ替える = 2 Hz
#define IDENTIFY_HALF_TICKS (2)

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="OSL の設定">

// ユーザー領域 (0x1000〜)
typedef struct {
    float co2_a;    // 0x1000 CO2 補正係数 a
    float co2_b;    // 0x1004 CO2 補正係数 b [ppm]
    float t_a;      // 0x1008 温度補正係数 a
    float t_b;      // 0x100C 温度補正係数 b [°C]
    float h_a;      // 0x1010 湿度補正係数 a
    float h_b;      // 0x1014 湿度補正係数 b [%RH]
} user_region_t;

static user_region_t       s_user;
static const user_region_t s_user_default = { 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f };


// 識別の点滅の残り [周期]。OSL_Task とメインループの計測処理だけが触る (どちらも割り込みの外)
static uint16_t s_identify_ticks = 0;

// 識別コマンド (OSL_Task から)。seconds = 0 は停止。
// 秒数は最大 255 なので、周期の数 (最大 2040) で数える (ms だと uint16 からあふれる)。
static void onIdentify(uint8_t seconds)
{
    s_identify_ticks = (uint16_t)seconds * TICKS_PER_SEC;
    if (s_identify_ticks == 0) LED_SetLow();
}

#define CH_COUNT            3

static const osl_channel_t s_channels[CH_COUNT] = {
    { 96, OSL_TYPE_FLOAT32, "CO2",  4, 0           },   // CO2 濃度 [ppm]
    { 62, OSL_TYPE_FLOAT32, "Temp", 4, OSL_CHF_AUX },   // 温度 [°C] (参考値)
    { 29, OSL_TYPE_FLOAT32, "RH",   4, OSL_CHF_AUX },   // 相対湿度 [%RH] (参考値)
};

static const osl_config_t s_osl = {
    .vendor_id        = OSL_VENDOR_POEM,
    .model_id         = MODEL_CO2_SCD43,
    .fw_major         = FW_MAJOR,
    .fw_minor         = FW_MINOR,
    .fw_patch         = FW_PATCH,
    .update_period_ms = SCD4X_INTERVAL_MS,
    .channel_count    = CH_COUNT,
    .channels         = s_channels,
    .capability       = OSL_CAP_CH_ATTR | OSL_CAP_EXT_STATUS | OSL_CAP_CMD_RESET
                      | OSL_CAP_CMD_IDENTIFY,
    .hw_rev           = 0,
    .avg_window_ms    = 0,                  // マイコンでは平均しない
    .warmup_ms        = SCD4X_INTERVAL_MS,  // 最初の結果は開始の 5 秒後
    .default_i2c_addr = OSL_DEFAULT_I2C_ADDR,
    .user_region      = &s_user,
    .user_size        = sizeof(s_user),
    .user_writable    = true,
    .user_default     = &s_user_default,
    .on_identify      = onIdentify,
    .on_user_changed  = NULL,       // 係数は計測のたびに読むので、変更時の処理は要らない
};

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="計測処理">

typedef enum {
    MEAS_OK,            // 新しい結果を読めた
    MEAS_WAIT,          // まだ次の結果が出ていない (5 秒の間)
    MEAS_FAIL,          // 通信に失敗した
} meas_result_t;

// 周期ごとに立つフラグ (RTC OVF で true に)
static volatile bool g_tick = false;

static meas_result_t measure(float *out)
{
    bool ready;
    if (!SCD4x_IsDataReady(&ready)) return MEAS_FAIL;
    if (!ready) return MEAS_WAIT;

    float co2, t, h;
    if (!SCD4x_ReadValue(&co2, &t, &h)) return MEAS_FAIL;

    // 補正係数は親機が I2C で書き換えるので、まとめて取り出す
    user_region_t u;
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
        u = s_user;
    }

    out[0] = u.co2_a * co2 + u.co2_b;
    out[1] = u.t_a   * t   + u.t_b;
    out[2] = u.h_a   * h   + u.h_b;
    return MEAS_OK;
}

// 最後に結果を読めてからの秒数
static uint8_t s_secs_since_data = 0;

static void publishStatus(uint8_t status)
{
    uint8_t st[CH_COUNT];
    for (uint8_t i = 0; i < CH_COUNT; i++) st[i] = status;
    OSL_Publish(NULL, st);
}

// 1 秒ごとに呼ぶ
static void pollSensor(void)
{
    float v[CH_COUNT];

    switch (measure(v)) {
        case MEAS_OK: {
            uint8_t st[CH_COUNT];
            for (uint8_t i = 0; i < CH_COUNT; i++) st[i] = OSL_ST_OK;
            OSL_Publish(v, st);
            OSL_SetNotReady(false);
            s_secs_since_data = 0;
            return;
        }
        case MEAS_FAIL:
            OSL_CountSensorError();
            break;
        default:
            break;
    }

    // 結果が出ていない間は、直前の値と状態をそのまま残す (5 秒に 1 回の値なので)。
    // 起動直後は「準備中」、開始し直した後は「センサ無応答」のまま、次の結果を待つ。
    if (++s_secs_since_data < SENSOR_TIMEOUT_SEC) return;

    // 結果が途絶えた: 異常として公開し、連続測定を開始し直す
    s_secs_since_data = 0;
    publishStatus(OSL_ST_NO_SENSOR);
    wdt_reset();            // 開始し直す処理は 0.5 秒止まる
    SCD4x_Initialize();
}

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="main">

// 周期タイマ用コールバック (RTC OVF, 4096/32768 = 125 ms)
static void tickHandler(void)
{
    g_tick = true;
}

int main(void)
{
    // WDT は SYSTEM_Initialize() 内で 4.1 秒周期に設定される。メインループで
    // 必ず wdt_reset() を呼ぶこと (v1 では呼び忘れで 4.1 秒ごとに再起動していた)。
    SYSTEM_Initialize();

    // SCD4x 用 TWI1 host の初期化 (MCC の SYSTEM_Initialize には含まれていない)
    TWI1_Initialize();

    OSL_Init(&s_osl);

    // SCD4x の起動を待ってから連続測定を開始する
    // (失敗しても、12 秒結果が出なければ開始し直す)
    DELAY_milliseconds(SCD4X_POWERUP_MS);
    SCD4x_Initialize();

    // RTC を 1 秒周期から 125 ms 周期へ。PER を縮める前に CNT を戻さないと、
    // CNT > PER のまま 0xFFFF まで回ってしまい、初回だけ 2 秒待つことになる。
    RTC_WriteCounter(0);
    RTC_WritePeriod(RTC_PERIOD_TICK);
    RTC_SetOVFIsrCallback(tickHandler);

    set_sleep_mode(SLEEP_MODE_IDLE);
    sei();

    OSL_SetNotReady(true);
    publishStatus(OSL_ST_NOT_READY);

    uint8_t tick_in_sec = 0;

    while (1)
    {
        wdt_reset();
        OSL_Task();     // EEPROM への保存、コマンドの実行

        if (g_tick)
        {
            g_tick = false;
            OSL_Tick(TICK_MS);

            // 識別の点滅 (2 Hz)。最後は必ず消灯で終わる
            if (s_identify_ticks) {
                s_identify_ticks--;
                if (s_identify_ticks && (s_identify_ticks / IDENTIFY_HALF_TICKS) & 1) LED_SetHigh();
                else                                                                 LED_SetLow();
            }

            if (++tick_in_sec >= TICKS_PER_SEC) {
                tick_in_sec = 0;
                pollSensor();
            }
        }

        // SCD4x は連続測定で動き続けるので、マイコンは IDLE スリープで割り込みを待つ
        sleep_mode();
    }
}

// </editor-fold>
