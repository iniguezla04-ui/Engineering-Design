/*
 * ICM-42670-P driver over SPI1 (mode 0, CS on PA4).
 * Register addresses / values from the ICM-42670-P datasheet, bank 0.
 */
#include "stm32f1xx.h"
#include "stm32f1xx_hal.h"
#include "imu.h"
#include "peripheralInit.h"
#include <math.h>

extern SPI_HandleTypeDef hspi1;

#define CS_PORT GPIOA
#define CS_PIN  GPIO_PIN_4

#define REG_ACCEL_DATA_X1 0x0B   // ACCEL X/Y/Z then GYRO X/Y/Z, 12 bytes, big-endian
#define REG_PWR_MGMT0     0x1F
#define REG_WHO_AM_I      0x75
#define SPI_READ          0x80

#define PWR_GYRO_LN_ACCEL_LN 0x0F  // GYRO_MODE = 11 (low noise), ACCEL_MODE = 11 (low noise)

#define BURST_LEN (1 + 12)         // address byte + 12 data bytes
#define ACCEL_LSB_PER_G          2048.0f
#define GYRO_LSB_PER_DPS           16.4f
#define IMU_SAMPLE_PERIOD_S         0.010f
#define PITCH_FILTER_ALPHA          0.98f
#define PITCH_STALE_TIMEOUT_MS       100U
#define PITCH_ACCEL_SIGN             1.0f  // +X points forward; positive means nose-up
#define PITCH_GYRO_SIGN             -1.0f  // +Y rotation is nose-down for this axis convention
#define RAD_TO_DEG                  57.2957795f
#define DEG_TO_RAD                   0.0174532925f
#define FWD_ACCEL_FILTER_ALPHA       0.90f  // low-pass at 100 Hz -> ~95 ms time constant
#define FWD_ACCEL_LIMIT_G            2.0f   // clamp so int16 milli-g can't overflow

static uint8_t tx[BURST_LEN];
static uint8_t rx[BURST_LEN];

static volatile imu_sample_t latest;
static volatile uint32_t sample_count;
static volatile uint32_t error_count;
static volatile int16_t pitch_cdeg;
static volatile uint32_t pitch_sample_tick;
static volatile uint8_t pitch_initialized;
static float pitch_estimate_deg;
static volatile int16_t fwd_accel_mg;
static float fwd_accel_g;

static inline void cs_low(void)  { HAL_GPIO_WritePin(CS_PORT, CS_PIN, GPIO_PIN_RESET); }
static inline void cs_high(void) { HAL_GPIO_WritePin(CS_PORT, CS_PIN, GPIO_PIN_SET); }

static uint8_t read_reg_blocking(uint8_t reg)
{
    uint8_t t[2] = { reg | SPI_READ, 0x00 };
    uint8_t r[2] = { 0 };
    cs_low();
    if (HAL_SPI_TransmitReceive(&hspi1, t, r, 2, 10) != HAL_OK) Error_Handler();
    cs_high();
    return r[1];
}

static void write_reg_blocking(uint8_t reg, uint8_t val)
{
    uint8_t t[2] = { reg & 0x7F, val };
    cs_low();
    if (HAL_SPI_Transmit(&hspi1, t, 2, 10) != HAL_OK) Error_Handler();
    cs_high();
}

uint8_t imu_init(void)
{
    HAL_Delay(2);                                  // power-up time
    uint8_t id = read_reg_blocking(REG_WHO_AM_I);
    write_reg_blocking(REG_PWR_MGMT0, PWR_GYRO_LN_ACCEL_LN);
    HAL_Delay(50);                                 // gyro start-up (>= 45 ms)

    tx[0] = REG_ACCEL_DATA_X1 | SPI_READ;          // rest of tx[] stays 0 (dummy bytes)
    return id;
}

void imu_start_read(void)
{
    if (HAL_SPI_GetState(&hspi1) != HAL_SPI_STATE_READY) return;  // previous read still running
    cs_low();
    if (HAL_SPI_TransmitReceive_IT(&hspi1, tx, rx, BURST_LEN) != HAL_OK) {
        cs_high();
        error_count++;
    }
}

static inline int16_t be16(const uint8_t *p) { return (int16_t)((p[0] << 8) | p[1]); }

static void update_pitch(const imu_sample_t *sample)
{
    const float ax = (float)sample->ax;
    const float ay = (float)sample->ay;
    const float az = (float)sample->az;
    const float lateral_vertical = sqrtf(ay * ay + az * az);
    const float accel_magnitude = sqrtf(ax * ax + ay * ay + az * az);
    const float accel_pitch = atan2f(PITCH_ACCEL_SIGN * ax, lateral_vertical) * RAD_TO_DEG;
    const uint8_t accel_is_gravity_dominant =
        accel_magnitude >= 0.75f * ACCEL_LSB_PER_G &&
        accel_magnitude <= 1.25f * ACCEL_LSB_PER_G;

    if (!pitch_initialized) {
        pitch_estimate_deg = accel_is_gravity_dominant ? accel_pitch : 0.0f;
        pitch_initialized = 1U;
    } else {
        const float gyro_pitch_dps =
            PITCH_GYRO_SIGN * ((float)sample->gy / GYRO_LSB_PER_DPS);
        pitch_estimate_deg += gyro_pitch_dps * IMU_SAMPLE_PERIOD_S;
        if (accel_is_gravity_dominant) {
            pitch_estimate_deg =
                PITCH_FILTER_ALPHA * pitch_estimate_deg +
                (1.0f - PITCH_FILTER_ALPHA) * accel_pitch;
        }
    }

    if (pitch_estimate_deg > 45.0f) pitch_estimate_deg = 45.0f;
    if (pitch_estimate_deg < -45.0f) pitch_estimate_deg = -45.0f;
    pitch_cdeg = (int16_t)(pitch_estimate_deg * 100.0f);

    // Forward acceleration with gravity removed. On a slope the X axis also sees
    // g*sin(pitch) (same sign convention as accel_pitch above), so subtract it.
    const float fwd_raw_g = PITCH_ACCEL_SIGN * ax / ACCEL_LSB_PER_G -
                            sinf(pitch_estimate_deg * DEG_TO_RAD);
    fwd_accel_g = FWD_ACCEL_FILTER_ALPHA * fwd_accel_g +
                  (1.0f - FWD_ACCEL_FILTER_ALPHA) * fwd_raw_g;
    if (fwd_accel_g >  FWD_ACCEL_LIMIT_G) fwd_accel_g =  FWD_ACCEL_LIMIT_G;
    if (fwd_accel_g < -FWD_ACCEL_LIMIT_G) fwd_accel_g = -FWD_ACCEL_LIMIT_G;
    fwd_accel_mg = (int16_t)(fwd_accel_g * 1000.0f);

    pitch_sample_tick = HAL_GetTick();
}

// Runs in SPI1 IRQ context when all BURST_LEN bytes are clocked
void HAL_SPI_TxRxCpltCallback(SPI_HandleTypeDef *h)
{
    if (h->Instance != SPI1) return;
    cs_high();
    latest.ax = be16(&rx[1]);
    latest.ay = be16(&rx[3]);
    latest.az = be16(&rx[5]);
    latest.gx = be16(&rx[7]);
    latest.gy = be16(&rx[9]);
    latest.gz = be16(&rx[11]);
    imu_sample_t sample = {
        latest.ax, latest.ay, latest.az,
        latest.gx, latest.gy, latest.gz
    };
    update_pitch(&sample);
    sample_count++;
}

void HAL_SPI_ErrorCallback(SPI_HandleTypeDef *h)
{
    if (h->Instance != SPI1) return;
    cs_high();
    error_count++;
}

uint32_t imu_get(imu_sample_t *out)
{
    // Copy with interrupts masked so we never get half of an old sample
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    *out = latest;
    uint32_t n = sample_count;
    __set_PRIMASK(primask);
    return n;
}

int16_t imu_pitch_cdeg(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    int16_t pitch = pitch_cdeg;
    uint32_t sample_tick = pitch_sample_tick;
    uint8_t initialized = pitch_initialized;
    __set_PRIMASK(primask);

    if (!initialized || (HAL_GetTick() - sample_tick) > PITCH_STALE_TIMEOUT_MS) return 0;
    return pitch;
}

int16_t imu_fwd_accel_mg(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    int16_t accel = fwd_accel_mg;
    uint32_t sample_tick = pitch_sample_tick;
    uint8_t initialized = pitch_initialized;
    __set_PRIMASK(primask);

    if (!initialized || (HAL_GetTick() - sample_tick) > PITCH_STALE_TIMEOUT_MS) return 0;
    return accel;
}

uint32_t imu_errors(void) { return error_count; }
