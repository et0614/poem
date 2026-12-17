#include "mcc_generated_files/system/clock.h" //F_CPUの設定
#include "mcc_generated_files/timer/delay.h"
#include "scd4x.h"
#include "i2c_master.h"
#include "utility.h"

// コマンド (データシート 表 9)
#define CMD_START_PERIODIC      0x21B1  // 連続測定の開始 (5 秒ごと)
#define CMD_STOP_PERIODIC       0x3F86  // 連続測定の停止。500 ms はほかのコマンドを受け付けない
#define CMD_READ_MEASUREMENT    0xEC05  // 結果の読み出し。1 ms 待ってから読む
#define CMD_GET_DATA_READY      0xE4B8  // 結果が出ているか。1 ms 待ってから読む

#define STOP_WAIT_MS            (500)
#define CMD_WAIT_MS             (1)

static bool sendCommand(uint16_t cmd)
{
    const uint8_t buf[2] = { (uint8_t)(cmd >> 8), (uint8_t)cmd };
    return I2C_Write(SCD4X_ADDR, buf, 2);
}

// コマンドを送り、1 ms 待ってから words 語 (1 語 = 2 バイト + CRC) を読む。
// CRC がすべて合えば true。
static bool readWords(uint16_t cmd, uint16_t *words, uint8_t count)
{
    uint8_t buffer[9];      // 最大 3 語
    const uint8_t len = (uint8_t)(count * 3);

    if (!sendCommand(cmd)) return false;
    DELAY_milliseconds(CMD_WAIT_MS);
    if (!I2C_Read(SCD4X_ADDR, buffer, len)) return false;

    for (uint8_t i = 0; i < count; i++) {
        const uint8_t *p = &buffer[i * 3];
        if (calc_crc8(p, 2) != p[2]) return false;
        words[i] = ((uint16_t)p[0] << 8) | p[1];
    }
    return true;
}

bool SCD4x_Initialize(void)
{
    // マイコンだけが再起動した (WDT など) 場合、センサは連続測定を続けたままで、
    // 開始コマンドを受け付けない。まず止めてから開始し直す。
    // 止まっているセンサにも停止コマンドは通るので、状態によらず同じ手順でよい。
    sendCommand(CMD_STOP_PERIODIC);
    DELAY_milliseconds(STOP_WAIT_MS);

    // 最初の結果は 5 秒後に出る
    return sendCommand(CMD_START_PERIODIC);
}

bool SCD4x_IsDataReady(bool *ready)
{
    *ready = false;

    uint16_t status;
    if (!readWords(CMD_GET_DATA_READY, &status, 1)) return false;

    // 下位 11 bit がすべて 0 なら、まだ出ていない (データシート 3.9.2 節)
    *ready = (status & 0x07FF) != 0;
    return true;
}

bool SCD4x_ReadValue(float *co2Value, float *tempValue, float *humiValue)
{
    *co2Value  = -99;
    *tempValue = -99;
    *humiValue = -99;

    // (CO2, CRC, 温度, CRC, 湿度, CRC)
    uint16_t w[3];
    if (!readWords(CMD_READ_MEASUREMENT, w, 3)) return false;

    // 換算 (データシート 3.6.2 節)
    *co2Value  = (float)w[0];
    *tempValue = -45.0f + 175.0f * (float)w[1] / 65535.0f;
    *humiValue = 100.0f * (float)w[2] / 65535.0f;
    return true;
}
