/*
 * plat_adc.c - NTC 温度采样（GPIO1 = ADC1_CH1）
 *
 * 分压：+3V3 -> R_fixed -> 节点 -> NTC -> GND
 * R_fixed 的设计值是 10 kΩ，但实际焊上去的阻值可以用 C3+NTCR= 配置
 * （读取的是 cfg.ntc_r_fixed，不是编译期常量）——手头没有 10 kΩ 时
 * 换任何 3.3k~100k 的阻值都能用，只是必须把实际值告诉固件。
 * 12 dB 衰减（0~2500 mV），必须用 ADC1（C3 的 ADC2 oneshot 不可用），
 * 必须做 curve_fitting 校准。1 s 采一次，16 次取中位数再一阶低通。
 */
#include "plat.h"
#include "plat_evt.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#define ADC_UNIT        ADC_UNIT_1
#define ADC_CHANNEL     ADC_CHANNEL_1     /* GPIO1 */
#define ADC_ATTEN       ADC_ATTEN_DB_12
#define ADC_BITWIDTH    ADC_BITWIDTH_DEFAULT
#define NTC_SAMPLES     16
#define NTC_PERIOD_MS   1000
#define NTC_ALPHA       0.2f

static adc_oneshot_unit_handle_t s_unit;
static adc_cali_handle_t         s_cali;
static bool                      s_ready;

esp_err_t plat_adc_init(void)
{
    adc_oneshot_unit_init_cfg_t uc = {
        .unit_id = ADC_UNIT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    esp_err_t e = adc_oneshot_new_unit(&uc, &s_unit);
    if (e != ESP_OK) {
        return e;
    }
    adc_oneshot_chan_cfg_t cc = {
        .atten = ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH,
    };
    e = adc_oneshot_config_channel(s_unit, ADC_CHANNEL, &cc);
    if (e != ESP_OK) {
        return e;
    }
    adc_cali_curve_fitting_config_t cf = {
        .unit_id = ADC_UNIT,
        .chan = ADC_CHANNEL,
        .atten = ADC_ATTEN,
        .bitwidth = ADC_BITWIDTH,
    };
    e = adc_cali_create_scheme_curve_fitting(&cf, &s_cali);
    if (e != ESP_OK) {
        /* 校准不可用时仍可读原始值，只是精度差些 */
        s_cali = NULL;
    }
    s_ready = true;
    return ESP_OK;
}

static void task_ntc(void *arg)
{
    (void)arg;
    float filt = 0.0f;
    bool  have = false;

    for (;;) {
        if (s_ready) {
            uint16_t raw[NTC_SAMPLES];
            for (int i = 0; i < NTC_SAMPLES; i++) {
                int v = 0;
                if (adc_oneshot_read(s_unit, ADC_CHANNEL, &v) != ESP_OK) {
                    v = 0;
                }
                if (v < 0) {
                    v = 0;
                }
                if (v > 4095) {
                    v = 4095;
                }
                raw[i] = (uint16_t)v;
            }
            uint16_t med = median_u16(raw, NTC_SAMPLES);
            int mv = 0;
            if (s_cali) {
                if (adc_cali_raw_to_voltage(s_cali, (int)med, &mv) != ESP_OK) {
                    mv = 0;
                }
            } else {
                mv = (int)((uint32_t)med * 3300u / 4095u);
            }
            float c = ntc_mv_to_c((float)mv, (float)g_app.cfg.ntc_r_fixed);
            if (c == c) {                    /* 非 NaN */
                filt = have ? ntc_lowpass(filt, c, NTC_ALPHA) : c;
                have = true;
                plat_evt_t e;
                memset(&e, 0, sizeof(e));
                e.type = EVT_TEMP;
                e.u.temp = filt;
                (void)plat_evt_post(&e);
            }
        }
        plat_kick();
        vTaskDelay(pdMS_TO_TICKS(NTC_PERIOD_MS));
    }
}

void plat_adc_start_task(void)
{
    xTaskCreate(task_ntc, "ntc", 3072, NULL, 2, NULL);
}
