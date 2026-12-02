#include "stm32f1xx.h"
#include "stm32f1xx_hal.h"
#include "controller.h"
#include "clockConfig.h"
#include "peripheralInit.h"
#include "imu.h"
#include "printf.h"

#define PRINT_PERIOD_MS 100   // status line rate (10 Hz)
#define IMU_DIVIDER     10    // IMU read every 10 TIM2 ticks -> 100 Hz
#define PITCH_DEADBAND_CDEG       200
#define PITCH_TRIM_PERCENT_PER_DEG 3
#define PITCH_TRIM_LIMIT_PERCENT   50

#ifndef PWM_SWEEP_STEP_MS
#define PWM_SWEEP_STEP_MS 50  // sweep test: ms per 1% step (10 s per full cycle)
#endif

extern TIM_HandleTypeDef htim2;
extern ADC_HandleTypeDef hadc1;

/* Written in ISRs, read in main() */
static uint16_t adc_dma_values[2];
static volatile uint16_t adc_in8;
static volatile uint16_t adc_in9;
static volatile uint32_t adc_count;
static volatile uint32_t tim_ticks;
static volatile uint16_t tim_latency_max;   // us from TIM2 update event to callback

int main(void) {

    HAL_Init();
    SystemClock_Config();

    GPIO_Init();
    TIM2_PWM_Init();
    ADC1_Init();
    SPI1_Init();
    usart_init();

    uint8_t id = imu_init();   // blocking SPI, done before the timer starts using SPI
    printf("\r\nboot: ICM-42670-P WHO_AM_I = 0x%02X (%s)\r\n",
           id, id == IMU_WHO_AM_I_VALUE ? "ok" : "UNEXPECTED");

    // Start the timer interrupt and PWM after all peripherals are configured.
    if (HAL_TIM_Base_Start_IT(&htim2) != HAL_OK) Error_Handler();   // update IRQ @ 1 kHz
    if (HAL_TIM_PWM_Start(&htim2, TIM_CHANNEL_2) != HAL_OK) Error_Handler();

    uint32_t next_print = HAL_GetTick();
    uint32_t last_ticks = 0, last_adc = 0, last_imu = 0;

    while (1) {
        if ((int32_t)(HAL_GetTick() - next_print) < 0) continue;
        next_print += PRINT_PERIOD_MS;

        // Snapshot ISR data with interrupts masked for a few cycles only
        __disable_irq();
        uint32_t ticks = tim_ticks;
        uint32_t nadc  = adc_count;
        uint16_t adc8  = adc_in8;
        uint16_t adc9  = adc_in9;
        uint16_t lat   = tim_latency_max;
        tim_latency_max = 0;
        __enable_irq();

        imu_sample_t s;
        uint32_t nimu = imu_get(&s);
        int16_t pitch_cdeg = imu_pitch_cdeg();

        uint32_t ccr  = __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2);
        uint32_t duty = ccr * 1000U / (__HAL_TIM_GET_AUTORELOAD(&htim2) + 1U);   // per mille

        const uint32_t scale = 1000U / PRINT_PERIOD_MS;   // counts per period -> Hz
        printf("t=%lu tim=%luHz lat<=%uus | adc8=%4u adc9=%4u (%luHz each) "
               "pitch=%d cdeg pwm=%lu.%lu%% | "
               "a=%6d %6d %6d g=%6d %6d %6d (%luHz err=%lu)\r\n",
               HAL_GetTick(), (ticks - last_ticks) * scale, lat,
               adc8, adc9, (nadc - last_adc) * scale, pitch_cdeg, duty / 10, duty % 10,
               s.ax, s.ay, s.az, s.gx, s.gy, s.gz,
               (nimu - last_imu) * scale, imu_errors());

        last_ticks = ticks;
        last_adc   = nadc;
        last_imu   = nimu;
    }
}

/* ---- HAL callbacks (run in interrupt context; keep them short) ---- */

// TIM2 update, 1 kHz: the control loop tick
void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim) {
    if (htim->Instance != TIM2) return;

    // TIM2 counts 1 us ticks from 0 after the update event, so CNT = latency
    uint16_t lat = (uint16_t)__HAL_TIM_GET_COUNTER(htim);
    if (lat > tim_latency_max) tim_latency_max = lat;
    tim_ticks++;

    // Pressure sets base duty; pitch applies a bounded grade trim.
#if defined(PWM_TEST_SWEEP)
    // Scope test build: triangle sweep 0% -> 100% -> 0% in 1% steps, ADC ignored.
    // One step every PWM_SWEEP_STEP_MS ticks (1 tick = 1 ms), 200 steps per cycle.
    uint32_t step = (tim_ticks / (PWM_SWEEP_STEP_MS)) % 200U;
    uint32_t pct  = step <= 100U ? step : 200U - step;
    uint32_t ccr  = (pct * (__HAL_TIM_GET_AUTORELOAD(htim) + 1U)) / 100U;
#elif defined(PWM_TEST_DUTY)
    // Scope test build: fixed duty in percent, ADC ignored
    uint32_t ccr = ((uint32_t)(PWM_TEST_DUTY) * (__HAL_TIM_GET_AUTORELOAD(htim) + 1U)) / 100U;
#else
    const uint32_t pwm_period = __HAL_TIM_GET_AUTORELOAD(htim) + 1U;
    const int32_t pitch = imu_pitch_cdeg();
    const int32_t abs_pitch = pitch < 0 ? -pitch : pitch;
    int32_t trim_percent = 0;
    if (abs_pitch > PITCH_DEADBAND_CDEG) {
        trim_percent = (abs_pitch - PITCH_DEADBAND_CDEG) *
                       PITCH_TRIM_PERCENT_PER_DEG / 100;
        if (trim_percent > PITCH_TRIM_LIMIT_PERCENT) {
            trim_percent = PITCH_TRIM_LIMIT_PERCENT;
        }
        if (pitch < 0) trim_percent = -trim_percent;
    }

    uint32_t ccr = ((uint32_t)adc_in8 * pwm_period) / 4096U;
    ccr = (ccr * (uint32_t)(100 + trim_percent)) / 100U;
    if (ccr > pwm_period) ccr = pwm_period;
#endif
    __HAL_TIM_SET_COMPARE(htim, TIM_CHANNEL_2, ccr);

    if (HAL_ADC_Start_DMA(&hadc1, (uint32_t *)adc_dma_values, 2U) != HAL_OK) Error_Handler();
    if (tim_ticks % IMU_DIVIDER == 0) imu_start_read();
}

// DMA completion means both regular ADC ranks have been captured.
void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef *hadc) {
    if (hadc->Instance != ADC1) return;
    adc_in8 = adc_dma_values[0];
    adc_in9 = adc_dma_values[1];
    adc_count++;
}

void HAL_ADC_ErrorCallback(ADC_HandleTypeDef *hadc) {
    if (hadc->Instance == ADC1) Error_Handler();
}
