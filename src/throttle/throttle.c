#include "stm32f1xx.h"
#include "throttle.h"

/* ---- Tuning ------------------------------------------------------------------
 * Tune with the wheels off the ground first, watching tgt= and duty= on the
 * status line. */

/* Input shaping */
#define THROTTLE_DEADBAND_PM   30    // bottom 3% of sensor travel reads as zero
#define THROTTLE_EXPO_PM      500    // 0 = linear, 1000 = full cubic (soft low end)

/* Pitch trim (moved here from controller.c; same behavior, now applied to the
 * target so it is ramped too) */
#define PITCH_DEADBAND_CDEG          200   // no trim within +-2 deg
#define PITCH_TRIM_PERCENT_PER_DEG     3
#define PITCH_TRIM_LIMIT_PERCENT      50

/* Ramp rates in per mille per second (1000 = 0 -> 100% in one second).
 * Internally the duty is tracked in parts per million so that, at 1 kHz, the
 * per-tick step in ppm equals the rate in per mille per second. */
#define RAMP_LOW_END_PM           200   // below 20% duty, use the gentle launch rate
#define RAMP_UP_LAUNCH_PM_PER_S   400   // 0 -> 20% in 0.5 s
#define RAMP_UP_PM_PER_S          800   // 20 -> 100% in 1.0 s
/* Releasing the throttle backs off faster than pressing it. If the motor driver
 * brakes on low duty, slow this down so letting go doesn't throw the rider. */
#define RAMP_DOWN_PM_PER_S       3000   // 100% -> 0 in ~0.33 s

/* IMU acceleration limit. Off by default until the IMU axis signs have been
 * checked on the real board: enable with `make ... ACCEL_LIMIT_MG=250`.
 * While forward acceleration is above the limit, the duty is not ramped up. */
/* #define ACCEL_LIMIT_MG 250 */

/* ----------------------------------------------------------------------------- */

#define PM_TO_PPM 1000U

static uint32_t duty_ppm;   // ramp state, only touched in the TIM2 ISR
static volatile throttle_status_t status;

static uint32_t apply_deadband(uint32_t x_pm)
{
    if (x_pm <= THROTTLE_DEADBAND_PM) return 0;
    return (x_pm - THROTTLE_DEADBAND_PM) * 1000U / (1000U - THROTTLE_DEADBAND_PM);
}

/* Blend of linear and cubic: fine control at small inputs, still reaches 100%. */
static uint32_t apply_expo(uint32_t x_pm)
{
    uint32_t cubic = (x_pm * x_pm / 1000U) * x_pm / 1000U;
    return ((1000U - THROTTLE_EXPO_PM) * x_pm + THROTTLE_EXPO_PM * cubic) / 1000U;
}

/* Nose-up adds duty, nose-down removes it, proportional beyond the deadband. */
static int32_t pitch_trim_percent(int32_t pitch_cdeg)
{
    int32_t abs_pitch = pitch_cdeg < 0 ? -pitch_cdeg : pitch_cdeg;
    if (abs_pitch <= PITCH_DEADBAND_CDEG) return 0;

    int32_t trim = (abs_pitch - PITCH_DEADBAND_CDEG) * PITCH_TRIM_PERCENT_PER_DEG / 100;
    if (trim > PITCH_TRIM_LIMIT_PERCENT) trim = PITCH_TRIM_LIMIT_PERCENT;
    return pitch_cdeg < 0 ? -trim : trim;
}

uint16_t throttle_update(uint16_t adc_raw, int16_t pitch_cdeg, int16_t fwd_accel_mg)
{
    /* 1. Shape the request */
    uint32_t x = (uint32_t)adc_raw * 1000U / 4095U;
    if (x > 1000U) x = 1000U;
    uint32_t target = apply_expo(apply_deadband(x));

    int32_t trim = pitch_trim_percent(pitch_cdeg);
    target = target * (uint32_t)(100 + trim) / 100U;
    if (target > 1000U) target = 1000U;

    /* 2. Ramp the output toward it */
    const uint32_t target_ppm = target * PM_TO_PPM;
    uint8_t limited = 0;

    if (target_ppm > duty_ppm) {
#ifdef ACCEL_LIMIT_MG
        if (fwd_accel_mg > (ACCEL_LIMIT_MG)) limited = 1;   // hold until accel drops
#else
        (void)fwd_accel_mg;
#endif
        if (!limited) {
            uint32_t step = duty_ppm < RAMP_LOW_END_PM * PM_TO_PPM
                          ? RAMP_UP_LAUNCH_PM_PER_S : RAMP_UP_PM_PER_S;
            uint32_t gap = target_ppm - duty_ppm;
            duty_ppm += gap < step ? gap : step;
        }
    } else {
        uint32_t gap = duty_ppm - target_ppm;
        duty_ppm -= gap < RAMP_DOWN_PM_PER_S ? gap : RAMP_DOWN_PM_PER_S;
    }

    const uint16_t duty_pm = (uint16_t)(duty_ppm / PM_TO_PPM);

    status.target_pm     = (uint16_t)target;
    status.duty_pm       = duty_pm;
    status.trim_percent  = (int16_t)trim;
    status.accel_limited = limited;
    return duty_pm;
}

void throttle_get_status(throttle_status_t *out)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    *out = status;
    __set_PRIMASK(primask);
}
