#ifndef THROTTLE_H
#define THROTTLE_H

#include <stdint.h>

/*
 * Throttle shaping without wheel-speed feedback. Pipeline, run once per 1 ms tick:
 *
 *   ADC -> filter -> linearize to force -> calibrate (rest..full)
 *       -> deadband with hysteresis -> expo curve -> pitch trim -> target duty
 *       -> asymmetric ramp (optionally held by the IMU accel limit) -> output duty
 *
 * Motor duty roughly sets the speed the motor settles at, so limiting how fast
 * the duty rises roughly limits acceleration.
 *
 * All duties are per mille (0..1000).
 */

typedef struct {
    uint16_t force;         // filtered, linearized FSR reading (see throttle.c)
    uint16_t target_pm;     // shaped throttle request, before ramping
    uint16_t duty_pm;       // ramped output actually applied to the PWM
    int16_t  trim_percent;  // pitch trim applied to the target
    uint8_t  accel_limited; // 1 if the IMU accel limit held the ramp this tick
} throttle_status_t;

/* Call once from the 1 kHz control tick. Returns the output duty, per mille. */
uint16_t throttle_update(uint16_t adc_raw, int16_t pitch_cdeg, int16_t fwd_accel_mg);

/* Latest status, for the status line. Safe to call from main(). */
void throttle_get_status(throttle_status_t *out);

#endif
