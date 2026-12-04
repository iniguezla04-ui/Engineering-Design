#ifndef THROTTLE_H
#define THROTTLE_H

#include <stdint.h>

/*
 * Throttle shaping without wheel-speed feedback. Pipeline, run once per 1 ms tick:
 *
 * At power-up the rider stands still for ~3.5 s while the rest force is measured;
 * the output stays at zero until then. The full force is learned while riding.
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

/* FSR calibration (see throttle.c): rest level measured at power-up, full level
 * learned while riding. The output stays at zero until RUN. */
typedef enum {
    CAL_SETTLE = 0,   // let the filter and rider settle
    CAL_REST,         // rider standing still: records the rest level
    CAL_RELEASE,      // waiting for the sensor to be released before arming
    CAL_RUN,          // normal throttle; full level keeps learning
} cal_phase_t;

typedef struct {
    uint8_t  phase;         // cal_phase_t
    uint16_t rest_force;    // force that maps to 0% throttle
    uint16_t full_force;    // force that maps to 100% throttle (rises while riding)
    uint16_t ms_left;       // time left in the current timed phase
} throttle_cal_t;

typedef struct {
    throttle_cal_t cal;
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
