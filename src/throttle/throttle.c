#include "stm32f1xx.h"
#include "throttle.h"

/* ---- Tuning ------------------------------------------------------------------
 * Tune with the wheels off the ground first, watching tgt= and duty= on the
 * status line. */

/* FSR input: filter -> linearize -> calibrate -> deadband -> expo
 *
 * "Force units" undo the voltage divider (FSR on top, fixed R to GND):
 *   force = 1024 * adc / (4095 - adc) = 1024 * R_fixed / R_fsr
 * FSR conductance is roughly proportional to force, so this is close to linear
 * in force. With R_fixed = 10k: R_fsr 30k -> ~340, 3k -> ~3400, 1k -> ~10240.
 *
 * The rest level is measured at power-up and the full level is learned while
 * riding (see "Calibration" below). FSR_FULL_FORCE is the starting full level;
 * FSR_REST_FORCE is only used with calibration off.
 * Override at build time: make FSR_REST_FORCE=500 FSR_FULL_FORCE=8000 */
#ifndef FSR_REST_FORCE
#define FSR_REST_FORCE        350   // foot resting normally -> throttle 0
#endif
#ifndef FSR_FULL_FORCE
#define FSR_FULL_FORCE      20000   // starting full level: this force -> 100% (measured ~20k)
#endif
#define FSR_ADC_CLAMP        4000   // keeps 4095 - adc away from zero (max ~43k units)
#define FSR_FILTER_SHIFT        4   // IIR, alpha = 1/16 at 1 kHz -> ~16 ms time constant

/* Calibration, no rider interaction beyond standing still at power-up:
 *   SETTLE  1.5 s  filter and rider settle (rider stands normally, or board is empty)
 *   REST    2 s    the highest force seen + margin becomes the rest level (0%).
 *                  If that peak is above FSR_CAL_REST_MAX the sensor was being
 *                  pressed, so it goes back to SETTLE and measures again.
 *   RELEASE        output stays zero until the request is inside the deadband,
 *                  so the board can't launch if the sensor was pressed at boot
 *   RUN            normal throttle. The full level (100%) starts at FSR_FULL_FORCE
 *                  and rises to the hardest *sustained* press seen, measured on a
 *                  slow (~256 ms) filter so bumps and impacts don't count. It never
 *                  falls, so the throttle can only get less sensitive during a ride.
 * Everything is relearned at each power-up. Disable with: make FSR_AUTOCAL=0 */
#ifndef FSR_AUTOCAL
#define FSR_AUTOCAL             1
#endif
#define FSR_CAL_SETTLE_MS    1500
#define FSR_CAL_REST_MS      2000
#define FSR_CAL_REST_MARGIN_PERCENT 20   // rest level = peak at rest + 20%...
#define FSR_CAL_REST_MARGIN_MIN    100   // ...but at least +100 units (noise when unloaded)
#define FSR_CAL_MIN_SPAN          2000   // full level is kept at least this far above rest
#define FSR_CAL_REST_MAX          5000   // rest peak above this = sensor pressed at boot:
                                         // measure again instead of accepting it
#define FSR_LEARN_SHIFT              8   // slow IIR for learning full: 1/256 at 1 kHz -> ~256 ms

/* Deadband with hysteresis, on the calibrated 0..1000 scale: the throttle engages
 * above ON and releases below OFF, so a foot resting at the edge can't chatter. */
#define THROTTLE_ON_PM         50
#define THROTTLE_OFF_PM        30
#define THROTTLE_EXPO_PM      500   // 0 = linear, 1000 = full cubic (soft low end);
                                    // retune after calibration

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

#if FSR_FULL_FORCE <= FSR_REST_FORCE
#error "FSR_FULL_FORCE must be greater than FSR_REST_FORCE"
#endif
#if THROTTLE_OFF_PM >= THROTTLE_ON_PM
#error "THROTTLE_OFF_PM must be below THROTTLE_ON_PM"
#endif

/* State, only touched in the TIM2 ISR */
static uint32_t duty_ppm;          // ramp output
static uint32_t adc_filt_q;        // filtered ADC, scaled by 2^FSR_FILTER_SHIFT
static uint8_t  filter_primed;
static uint8_t  engaged;           // deadband hysteresis state
static uint32_t rest_force = FSR_REST_FORCE;   // active calibration
static uint32_t full_force = FSR_FULL_FORCE;
static uint8_t  cal_phase = FSR_AUTOCAL ? CAL_SETTLE : CAL_RELEASE;
static uint32_t learn_filt_q;      // slow-filtered force, scaled by 2^FSR_LEARN_SHIFT
static uint32_t cal_ticks;         // ticks spent in the current phase
static uint32_t cal_peak;          // highest force seen in the current phase

static volatile throttle_status_t status;

static uint32_t filter_adc(uint16_t adc)
{
    const uint32_t in_q = (uint32_t)adc << FSR_FILTER_SHIFT;
    if (!filter_primed) {
        adc_filt_q = in_q;
        filter_primed = 1;
    } else {
        // filt += (in - filt) / 2^shift, done in signed math
        adc_filt_q = (uint32_t)((int32_t)adc_filt_q +
                                (((int32_t)in_q - (int32_t)adc_filt_q) >> FSR_FILTER_SHIFT));
    }
    return adc_filt_q >> FSR_FILTER_SHIFT;
}

/* Undo the divider: 1024 * adc / (4095 - adc), roughly proportional to force. */
static uint32_t adc_to_force(uint32_t adc)
{
    if (adc > FSR_ADC_CLAMP) adc = FSR_ADC_CLAMP;
    return adc * 1024U / (4095U - adc);
}

/* Map rest..full force to 0..1000. */
static uint32_t calibrate(uint32_t force)
{
    if (force <= rest_force) return 0;
    if (force >= full_force) return 1000;
    return (force - rest_force) * 1000U / (full_force - rest_force);
}

static void cal_enter(cal_phase_t phase)
{
    cal_phase = (uint8_t)phase;
    cal_ticks = 0;
    cal_peak  = 0;
}

/* Raises the full level to the hardest sustained press. Called every tick in RUN. */
static void learn_full(uint32_t force)
{
    const uint32_t in_q = force << FSR_LEARN_SHIFT;   // force <= ~43k, fits easily
    learn_filt_q = (uint32_t)((int32_t)learn_filt_q +
                              (((int32_t)in_q - (int32_t)learn_filt_q) >> FSR_LEARN_SHIFT));
    const uint32_t sustained = learn_filt_q >> FSR_LEARN_SHIFT;
    if (sustained > full_force) full_force = sustained;
}

/* Runs the calibration. Returns 1 while the output must be held at zero. */
static uint8_t cal_step(uint32_t force)
{
    cal_ticks++;
    if (force > cal_peak) cal_peak = force;

    switch (cal_phase) {
    case CAL_SETTLE:
        if (cal_ticks >= FSR_CAL_SETTLE_MS) cal_enter(CAL_REST);
        break;

    case CAL_REST:
        if (cal_ticks >= FSR_CAL_REST_MS) {
            if (cal_peak > FSR_CAL_REST_MAX) {   // pressed during boot: try again
                cal_enter(CAL_SETTLE);
                break;
            }
            uint32_t margin = cal_peak * FSR_CAL_REST_MARGIN_PERCENT / 100U;
            if (margin < FSR_CAL_REST_MARGIN_MIN) margin = FSR_CAL_REST_MARGIN_MIN;
            rest_force = cal_peak + margin;
            // A heavy rider (or a sensor preloaded by the mount) can rest above the
            // starting full level: keep a usable span above rest.
            if (full_force < rest_force + FSR_CAL_MIN_SPAN) full_force = rest_force + FSR_CAL_MIN_SPAN;
            cal_enter(CAL_RELEASE);
        }
        break;

    case CAL_RELEASE:
        // Arm only once the request is inside the deadband, so a sensor pressed at
        // power-up doesn't launch the board.
        if (calibrate(force) < THROTTLE_OFF_PM) {
            learn_filt_q = force << FSR_LEARN_SHIFT;
            cal_enter(CAL_RUN);
        }
        break;

    case CAL_RUN:
#if FSR_AUTOCAL
        learn_full(force);
#endif
        break;

    default:
        break;
    }
    return cal_phase != CAL_RUN;
}

static uint16_t cal_ms_left(void)
{
    uint32_t len = cal_phase == CAL_SETTLE ? FSR_CAL_SETTLE_MS
                 : cal_phase == CAL_REST   ? FSR_CAL_REST_MS : 0;
    return (uint16_t)(len > cal_ticks ? len - cal_ticks : 0);
}

/* Engage above ON, release below OFF; rescale so engaged output starts near 0. */
static uint32_t apply_deadband(uint32_t x_pm)
{
    if (!engaged && x_pm >= THROTTLE_ON_PM) engaged = 1;
    else if (engaged && x_pm < THROTTLE_OFF_PM) engaged = 0;

    if (!engaged) return 0;
    return (x_pm - THROTTLE_OFF_PM) * 1000U / (1000U - THROTTLE_OFF_PM);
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
    const uint32_t adc   = filter_adc(adc_raw);
    const uint32_t force = adc_to_force(adc);
    const uint8_t  hold  = cal_step(force);
    uint32_t target = hold ? 0 : apply_expo(apply_deadband(calibrate(force)));

    int32_t trim = pitch_trim_percent(pitch_cdeg);
    target = target * (uint32_t)(100 + trim) / 100U;
    if (target > 1000U) target = 1000U;
    if (hold) target = 0;   // pitch trim can't add duty during calibration either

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

    status.cal.phase         = cal_phase;
    status.cal.rest_force    = (uint16_t)rest_force;
    status.cal.full_force    = (uint16_t)full_force;
    status.cal.ms_left       = cal_ms_left();
    status.force         = (uint16_t)force;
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
