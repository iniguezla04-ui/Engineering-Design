#include "stm32f1xx.h"
#include "stm32f1xx_hal.h"
#include "controller.h"
#include "clockConfig.h"
#include "peripheralInit.h"
#include "imu.h"
#include "throttle.h"
#include "printf.h"

#define PRINT_PERIOD_MS 100   // status line rate (10 Hz)
#define IMU_DIVIDER     10    // IMU read every 10 TIM2 ticks -> 100 Hz

#ifndef PWM_SWEEP_STEP_MS
#define PWM_SWEEP_STEP_MS 50  // sweep test: ms per 1% step (10 s per full cycle)
#endif

/* Upper duty limit, per mille, applied to every mode (throttle and scope tests).
 * Keeps a short low pulse in each period so the ESC capture always sees edges
 * instead of a DC-high signal. Override: make PWM_MAX_DUTY_PM=950 */
#ifndef PWM_MAX_DUTY_PM
#define PWM_MAX_DUTY_PM 980
#endif
#if PWM_MAX_DUTY_PM > 1000
#error "PWM_MAX_DUTY_PM is per mille and must be <= 1000"
#endif

/* Lower duty limit, per mille, applied to every mode. Zero throttle outputs this
 * instead of 0%, so the ESC capture never sees a DC-low signal either.
 * Override: make PWM_MIN_DUTY_PM=30 */
#ifndef PWM_MIN_DUTY_PM
#define PWM_MIN_DUTY_PM 10
#endif
#if PWM_MIN_DUTY_PM >= PWM_MAX_DUTY_PM
#error "PWM_MIN_DUTY_PM must be below PWM_MAX_DUTY_PM"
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

#if !defined(PWM_TEST_SWEEP) && !defined(PWM_TEST_DUTY)
/* Prints one line each time the startup calibration changes phase. */
static void print_cal_prompt(const throttle_cal_t *cal)
{
    static int last_phase = -1;
    if (cal->phase == last_phase) return;
    last_phase = cal->phase;

    switch (cal->phase) {
    case CAL_SETTLE:
        printf("cal: stand still on the board, don't press the sensor (%u ms)\r\n", cal->ms_left);
        break;
    case CAL_REST:
        printf("cal: measuring rest level (%u ms)\r\n", cal->ms_left);
        break;
    case CAL_RELEASE:
        printf("cal: rest=%u. Waiting for the sensor to be released\r\n", cal->rest_force);
        break;
    case CAL_RUN:
        printf("cal: throttle armed (rest=%u, full starts at %u and learns)\r\n",
               cal->rest_force, cal->full_force);
        break;
    default:
        break;
    }
}
#endif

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
        int16_t fwd_mg = imu_fwd_accel_mg();
        throttle_status_t th;
        throttle_get_status(&th);
#if !defined(PWM_TEST_SWEEP) && !defined(PWM_TEST_DUTY)
        print_cal_prompt(&th.cal);
#endif

        uint32_t ccr  = __HAL_TIM_GET_COMPARE(&htim2, TIM_CHANNEL_2);
        uint32_t duty = ccr * 1000U / (__HAL_TIM_GET_AUTORELOAD(&htim2) + 1U);   // per mille

#ifdef DEBUG
        const uint32_t scale = 1000U / PRINT_PERIOD_MS;   // counts per period -> Hz
        printf("t=%lu tim=%luHz lat<=%uus | adc8=%4u adc9=%4u (%luHz each) "
               "pitch=%d cdeg fwd=%d mg | force=%u cal=%u..%u tgt=%u.%u%% duty=%u.%u%% trim=%d%%%s pwm=%lu.%lu%% | "
               "a=%6d %6d %6d g=%6d %6d %6d (%luHz err=%lu)\r\n",
               HAL_GetTick(), (ticks - last_ticks) * scale, lat,
               adc8, adc9, (nadc - last_adc) * scale, pitch_cdeg, fwd_mg, th.force, th.cal.rest_force, th.cal.full_force,
               th.target_pm / 10, th.target_pm % 10, th.duty_pm / 10, th.duty_pm % 10,
               th.trim_percent, th.accel_limited ? " LIM" : "", duty / 10, duty % 10,
               s.ax, s.ay, s.az, s.gx, s.gy, s.gz,
               (nimu - last_imu) * scale, imu_errors());
#endif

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
    // Pressure (PB0) is shaped, pitch-trimmed and ramped in throttle.c.
    // CCR2 is preloaded, so the new duty takes effect at the next period boundary.
    const uint32_t pwm_period = __HAL_TIM_GET_AUTORELOAD(htim) + 1U;
    uint16_t duty_pm = throttle_update(adc_in8, imu_pitch_cdeg(), imu_fwd_accel_mg());
    uint32_t ccr = (uint32_t)duty_pm * pwm_period / 1000U;
#endif
    const uint32_t ccr_max = (uint32_t)(PWM_MAX_DUTY_PM) * (__HAL_TIM_GET_AUTORELOAD(htim) + 1U) / 1000U;
    const uint32_t ccr_min = (uint32_t)(PWM_MIN_DUTY_PM) * (__HAL_TIM_GET_AUTORELOAD(htim) + 1U) / 1000U;
    if (ccr > ccr_max) ccr = ccr_max;
    if (ccr < ccr_min) ccr = ccr_min;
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
