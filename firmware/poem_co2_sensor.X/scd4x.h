/*
 * File:   scd4x.h
 *
 * Sensirion SCD4x (SCD43) CO2 センサのドライバ。
 * 連続測定モード (5 秒ごと) で動かし、結果が出たら読むだけにする。
 * コマンドは 16 bit、データは 2 バイトごとに CRC-8 が付く (データシート 3.3 節)。
 */

#ifndef SCD4X_H
#define	SCD4X_H

#ifdef	__cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>

// SCD4x の I2C アドレス (固定)
#define SCD4X_ADDR          (0x62)

// 電源を入れてからコマンドを受け付けるまでの時間 [ms] (データシート 2.4 節)
#define SCD4X_POWERUP_MS    (30)

// 連続測定の結果が出る間隔 [ms]
#define SCD4X_INTERVAL_MS   (5000)

// 連続測定を開始する。すでに測定中でもよい (先に停止してから開始し直す)。
// 停止のあと 500 ms 待つので、呼ぶと 0.5 秒ほど止まる。
bool SCD4x_Initialize(void);

// 新しい結果が出ているかを調べる。通信に失敗したら false (*ready は false)。
bool SCD4x_IsDataReady(bool *ready);

// 結果を読む。CO2 [ppm]、温度 [°C]、相対湿度 [%RH]。
// 結果はセンサの中で 1 回読むと消える。結果が無いとき・CRC 不一致・NACK で false。
bool SCD4x_ReadValue(float *co2Value, float *tempValue, float *humiValue);

#ifdef	__cplusplus
}
#endif

#endif	/* SCD4X_H */
