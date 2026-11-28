 /*
 * AVR128DB32 による風速計子機 (PoEM 用 OSL v2 子機)、v03 回路 (新しい基板、hardware/velocity_sensor) 用。
 * 定温熱線式風速計の電圧を読み取り、風速 [m/s] に換算して OSL 共通レジスタ v2 で
 * TWI0 スレーブとして親機に提供する。共通部は ../osl_common/osl_slave.c。
 * 計測の処理は mlogger の mlogger_velocity_sensor_v03.X (動作確認済み) に合わせている。
 *
 * v02 回路 (古い基板、../poem_velocity_sensor_v02.X) からの違い:
 *   - 熱線は PNP (ハイサイド) で駆動し、電源は TPS61099 の約 4.3 V (EN = PF4、MCC の名前は SLP)
 *   - 差動アンプを廃止し、ブリッジ電圧を R10/R11 (10k/10k) で 1/2 に分圧して PF5 (AIN21) で読む
 *   - ADC の基準は内蔵 2.048 V (外付けの 2.0 V 基準 IC は廃止)
 *
 * ch0 = 風速 [m/s]       (BACnet unit 74)
 * ch1 = ブリッジ電圧 [V] (BACnet unit 5、補助値)
 *
 * ユーザー領域 (0x1000〜):
 *   0x1000 enable (u8)    風速計回路 (5V 昇圧・熱線) の入切。起動時は必ず 1 にする
 *   0x1001 filter_n (u8)  平滑化フィルタの係数 (0〜20)
 *   0x1004 E0, m1, lnC1, m2, lnC2 (float×5)  King の法則の係数 (E はブリッジ電圧)
 *   0x1018 m3, lnC3, vSplit1, vSplit2 (float×4)
 *
 * 計測は 20 ms 周期 (ADC + 指数平滑)。親機には 500 ms ごとに新しい値を公開する。
 * LED (接続確認用、PD5) は識別コマンドで 2 Hz で点滅させる (PoEM Link・ほかの子機と同じ速さ)。
 * 工場リセットのスイッチは持たない。上位機器からアドレス・名前・ユーザー領域を書き換えて戻す。
 */

// <editor-fold defaultstate="collapsed" desc="include">

#include "mcc_generated_files/system/system.h"
#include "mcc_generated_files/adc/adc0.h"
#include "mcc_generated_files/system/pins.h"
#include "mcc_generated_files/timer/rtc.h"

#include "smooth_filter.h"
#include "osl_slave.h"

#include <util/atomic.h>
#include <string.h>
#include <math.h>
#include <avr/sleep.h>
#include <avr/wdt.h>

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="定数">

// ファームウェアの版
#define FW_MAJOR        2
#define FW_MINOR        0
#define FW_PATCH        0

// model_id (仕様 §6.1)
#define MODEL_VEL_HOTWIRE   0x0201

#define HEATING_MSEC    (5000)  // 白金抵抗予熱時間 [msec]
#define TICK_MS         (20)    // タイマ割り込み間隔 [msec] (RTC PER = 654 → 32768/655 Hz)

// 新しい値を公開する周期 [ms]。計測そのものは 20 ms ごとに行い、指数平滑で均す。
#define PUBLISH_MS      (500)
#define PUBLISH_TICKS   (PUBLISH_MS / TICK_MS)

// 識別表示の点滅の半周期 [ms] (2 Hz)
#define IDENTIFY_HALF_MS (250)

// ブリッジ電圧の分圧比 (R10 + R11) / R11 = (10k + 10k) / 10k。
// 抵抗の許容差 1% の分だけ絶対値はずれるが、風速は 1 台ずつ校正するので影響しない。
#define BRIDGE_DIVIDER  (2.0f)

// 起動してから昇圧回路 (熱線) を入れるまでの待ち [ms]。
// 昇圧回路は起動の瞬間に、出力のコンデンサ (22 uF x 2) と冷えた熱線に向けて 1 A 前後を引く。
// PoEM Link や CP2112 の 3.3 V (LDO 200 mA 程度) ではまかなえず、電源が 1.5 V まで落ちて
// マイコンがリセットし、起動 -> 昇圧 -> リセットを 4.4 ms ごとに繰り返した (2026-11-28、オシロで確認)。
// 入口側のコンデンサを満充電にしてから入れるため、また挿した瞬間の上位機器のリセットと
// 重ならないように、起動後しばらく待つ。
#ifndef BOOST_START_DELAY_MS
#define BOOST_START_DELAY_MS (500)
#endif

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="OSL の設定">

#pragma pack(push, 1)
typedef struct {
    uint8_t enable;         // 0x1000
    uint8_t filter_n;       // 0x1001
    uint8_t reserved[2];    // 0x1002 float の整列用
    float   E0;             // 0x1004 無風電圧 [V]
    float   m1;             // 0x1008
    float   lnC1;           // 0x100C
    float   m2;             // 0x1010
    float   lnC2;           // 0x1014
    float   m3;             // 0x1018
    float   lnC3;           // 0x101C
    float   vSplit1;        // 0x1020 [m/s]
    float   vSplit2;        // 0x1024 [m/s]
} user_region_t;
#pragma pack(pop)

static user_region_t       s_user;
static const user_region_t s_user_default = {
    .enable   = 1,
    .filter_n = 6,
    // mlogger_velocity_sensor_v03.X の既定値 (v03 回路の代表的な校正値。1 台ずつ校正し直す)
    .E0 = 2.5775f, .m1 = 1.0954f, .lnC1 = -1.5890f, .m2 = 1.8482f, .lnC2 = -2.0683f,
    .m3 = 2.1628f, .lnC3 = -2.5764f, .vSplit1 = 0.41f, .vSplit2 = 2.50f,
};

static const osl_channel_t s_channels[2] = {
    { 74, OSL_TYPE_FLOAT32, "Vel",  3, 0           },   // 風速 [m/s]
    {  5, OSL_TYPE_FLOAT32, "Volt", 4, OSL_CHF_AUX },   // ブリッジ電圧 [V]
};

static void onIdentify(uint8_t seconds);
static void onUserChanged(void);

static const osl_config_t s_osl = {
    .vendor_id        = OSL_VENDOR_POEM,
    .model_id         = MODEL_VEL_HOTWIRE,
    .fw_major         = FW_MAJOR,
    .fw_minor         = FW_MINOR,
    .fw_patch         = FW_PATCH,
    .update_period_ms = PUBLISH_MS,
    .channel_count    = 2,
    .channels         = s_channels,
    .capability       = OSL_CAP_CH_ATTR | OSL_CAP_EXT_STATUS | OSL_CAP_CMD_RESET
                      | OSL_CAP_CMD_IDENTIFY,
    .hw_rev           = 3,              // v03 回路
    .avg_window_ms    = 0,              // 平均ではなく指数平滑 (filter_n)
    .warmup_ms        = HEATING_MSEC,
    .default_i2c_addr = OSL_DEFAULT_I2C_ADDR,
    .user_region      = &s_user,
    .user_size        = sizeof(s_user),
    .user_writable    = true,
    .user_default     = &s_user_default,
    .on_identify      = onIdentify,
    .on_user_changed  = onUserChanged,
};

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="変数">

static volatile uint8_t tick_count = 0;
static uint16_t heating_timer = HEATING_MSEC;
static uint32_t identify_ms   = 0;      // 識別表示の残り時間 (255 秒 = 255000 ms は uint16 からあふれる)
static uint8_t  enabled       = 1;      // 現在の風速計回路の状態
static uint16_t boost_delay_ms = BOOST_START_DELAY_MS;   // 起動後、昇圧回路を入れるまでの残り [ms]

// 風速電圧平滑化フィルタ
static SmoothFilter velFilter;

// 予熱明けの最初の計測で、フィルタを実測値で初期化するためのフラグ。0 mV から平滑化を
// 始めると、予熱明けの数百 ms は立ち上がり途中の低い電圧 (= 0 m/s) が有効値として出てしまう
// (mlogger の v03 で 2026-10-22 に確認)。
static bool velFilterNeedSeed = true;

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="風速測定">

// ADC の設定を v03 回路に合わせる (MCC の生成物は v02 回路のままなので、ここで上書きする)。
//   - 基準: 内蔵 2.048 V (v02 回路は外付けの 2.0 V 基準 IC を VREFA で使っていた)
//   - クロック: CLK_PER 24 MHz を 16 分周して 1.5 MHz (ADC の上限 2 MHz に収める)
//   - 基準を入れた後の最初の変換の待ち: DLY16 (mlogger v03 と同じ)
static void adcSetupV03(void)
{
    VREF.ADC0REF = VREF_REFSEL_2V048_gc;
    ADC0.CTRLC   = ADC_PRESC_DIV16_gc;
    ADC0.CTRLD   = ADC_INITDLY_DLY16_gc;
}

// ADC 端子 (分圧後) の電圧を AD 変換 (mV, 0-2047)
static uint32_t adcVelocityVoltage(void)
{
    ADC0_ChannelSelect(ADC0_CHANNEL_AIN21);
    ADC0.SAMPCTRL = 0;
    ADC0_ConversionStart();
    while (!ADC0_IsConversionDone());
    adc_accumulate_t acc_val = ADC0_AccumulatedResultGet();

    uint32_t safe_val = (uint32_t)acc_val;
    // 12bit (4096)、128 回累積 -> AVR の仕様で 3bit 切り捨てられるので 16 倍の値になる。
    // 基準 2.048 V なので mV = acc * 2048 / (4096 * 16) = acc / 32
    return safe_val * 2048UL / (4096UL * 16UL);
}

// ADC 端子の電圧を平滑化し、分圧比を戻したブリッジ電圧 [V] を返す。
// フィルタは int32 の範囲に収めるため、ADC 端子の mV (0-2047) のまま掛ける。
static float sampleVelocityVoltage(void)
{
    uint32_t voltage_mv = adcVelocityVoltage();
    if (velFilterNeedSeed) {
        uint8_t n;
        ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { n = s_user.filter_n; }
        SF_Init(&velFilter, n, (int32_t)voltage_mv);   // 予熱明けの最初の 1 点: 実測値から始める
        velFilterNeedSeed = false;
    } else {
        SF_Apply(&velFilter, (int32_t)voltage_mv);
    }
    return (float)velFilter.out_y * 0.001f * BRIDGE_DIVIDER;
}

// ブリッジ電圧 [V] から風速 [m/s] を計算する。
// King の法則 v = exp(m * ln(E^2 - E0^2) + lnC) を 3 区分でフィット。
static float computeVelocity(float voltage_v)
{
    user_region_t u;
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
        u = s_user;     // 係数は親機が I2C で書き換えるので、まとめて取り出す
    }

    float evv = voltage_v * voltage_v - u.E0 * u.E0;
    if (evv <= 0.0f) return 0.0f;

    float lnev  = logf(evv);
    float vel_f = expf(lnev * u.m1 + u.lnC1);
    if (u.vSplit1 <= vel_f) {
        vel_f = expf(lnev * u.m2 + u.lnC2);
        if (u.vSplit2 <= vel_f) vel_f = expf(lnev * u.m3 + u.lnC3);
    }
    return vel_f;
}

// 風速計回路の入切。入れたら予熱からやり直す。
static void applyEnable(uint8_t enable)
{
    if (enable && !enabled) {
        heating_timer     = HEATING_MSEC;
        velFilterNeedSeed = true;   // 熱線 OFF 中の古い値から平滑化しない
    }
    enabled = enable ? 1 : 0;
    if (enabled) SLP_SetHigh();
    else         SLP_SetLow();
}

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="OSL のコールバック (割り込みの外)">

static void onIdentify(uint8_t seconds)
{
    identify_ms = (uint32_t)seconds * 1000UL;
    if (identify_ms == 0) LED_SetLow();
}

// 親機がユーザー領域を書き換えたとき: enable と filter_n を反映する
static void onUserChanged(void)
{
    uint8_t en, n;
    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) {
        en = s_user.enable;
        n  = s_user.filter_n;
    }
    if (boost_delay_ms == 0) applyEnable(en);   // 起動後の待ちの間は、待ちが明けたときに反映する
    SF_Init(&velFilter, n, velFilter.out_y);
}

// </editor-fold>

// <editor-fold defaultstate="collapsed" desc="main">

// 20 ms タイマ用コールバック
static void tickHandler(void)
{
    if (tick_count < 255) tick_count++;
}

int main(void)
{
    // WDT は SYSTEM_Initialize() 内で 4.1 秒周期に設定される。メインループで
    // 必ず wdt_reset() を呼ぶこと。
    SYSTEM_Initialize();
    adcSetupV03();

    OSL_Init(&s_osl);

    // 風速計回路は起動時に必ず入れる (保存されていた enable によらない)。
    // 親機から給電されていて低消費電力の必要は無い。
    s_user.enable = 1;
    enabled = 0;

    SF_Init(&velFilter, s_user.filter_n, 0);
    RTC_SetOVFIsrCallback(tickHandler);

    set_sleep_mode(SLEEP_MODE_IDLE);
    sei();

    OSL_SetNotReady(true);
    uint8_t publish_div = 0;

    while (1)
    {
        wdt_reset();
        OSL_Task();     // EEPROM への保存、コマンドの実行、設定変更の反映

        if (tick_count)
        {
            ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { tick_count--; }
            OSL_Tick(TICK_MS);

            // 起動後の待ちが明けたら昇圧回路を入れる (BOOST_START_DELAY_MS)。
            // 待ちの間に上位機器が enable を書いた場合は、その値を使う。
            if (boost_delay_ms) {
                boost_delay_ms = (boost_delay_ms < TICK_MS) ? 0 : (uint16_t)(boost_delay_ms - TICK_MS);
                if (boost_delay_ms == 0) {
                    uint8_t en;
                    ATOMIC_BLOCK(ATOMIC_RESTORESTATE) { en = s_user.enable; }
                    applyEnable(en);
                }
            }

            // 識別表示 (2 Hz の点滅)
            if (identify_ms) {
                identify_ms = (identify_ms < TICK_MS) ? 0 : identify_ms - TICK_MS;
                if (identify_ms && (identify_ms / IDENTIFY_HALF_MS) & 1) LED_SetHigh();
                else                                                     LED_SetLow();
            }

            // 残予熱時間
            heating_timer = (heating_timer < TICK_MS) ? 0 : (uint16_t)(heating_timer - TICK_MS);

            // 計測 (20 ms ごと)。予熱中と回路 OFF 中は計測しない。
            bool ready = enabled && heating_timer == 0;
            float v[2] = { 0.0f, 0.0f };
            if (ready) {
                v[1] = sampleVelocityVoltage();
                v[0] = computeVelocity(v[1]);
            }

            // 公開 (500 ms ごと)
            if (++publish_div >= PUBLISH_TICKS) {
                publish_div = 0;
                uint8_t st[2];
                if (ready) {
                    st[0] = st[1] = OSL_ST_OK;
                    OSL_Publish(v, st);
                } else {
                    // 予熱中は準備中、回路 OFF 中は「計測していない」ので異常として示す
                    st[0] = st[1] = (enabled || boost_delay_ms) ? OSL_ST_NOT_READY : OSL_ST_UNRELIABLE;
                    OSL_Publish(NULL, st);
                }
                OSL_SetNotReady((enabled || boost_delay_ms) && !ready);
            }
        }

        // スリープは IDLE 固定。RTC が RUNSTDBY disabled のため、PWR_DOWN では
        // tick が来ず wdt_reset() を呼べなくなり、WDT で再起動してしまう。
        sleep_mode();
    }
}

// </editor-fold>
