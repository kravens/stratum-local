#ifndef VARDIFF_H_
#define VARDIFF_H_

#include <stdint.h>
#include <stdbool.h>
#include <time.h>

typedef struct {
    double target_share_time_sec; /* Target seconds per share (e.g. 15.0s = 4 shares/min) */
    double min_difficulty;        /* Floor difficulty (e.g. 1.0 or 16384.0) */
    double max_difficulty;        /* Ceiling difficulty (e.g. 16777216.0) */
    double retarget_interval_sec; /* Seconds between retarget evaluations (e.g. 30.0s) */
    double variance_tolerance;    /* Allowed variance tolerance fraction (e.g. 0.25 = ±25%) */
    double ema_alpha;             /* Exponential moving average weight (e.g. 0.3) */
} vardiff_config_t;

typedef struct {
    double current_diff;
    double next_diff;             /* Pending retarget to advertise in Message 0x06 (0.0 = keep current) */
    time_t last_share_time;       /* Timestamp of most recent share */
    time_t window_start_time;     /* Timestamp when current retarget window started */
    uint32_t shares_in_window;    /* Number of shares received in current window */
    double ema_interval;          /* Exponential moving average of share arrival interval in seconds */
} vardiff_state_t;

/* Initialize default vardiff configuration */
void vardiff_default_config(vardiff_config_t *cfg);

/* Initialize a worker's vardiff tracking state */
void vardiff_init_state(const vardiff_config_t *cfg, vardiff_state_t *state, double initial_diff);

/* Record a valid share arrival.
 * Updates EMA interval and checks if window duration has elapsed.
 * Returns true if a difficulty adjustment was calculated and set in state->next_diff.
 */
bool vardiff_record_share(const vardiff_config_t *cfg, vardiff_state_t *state, time_t now);

/* Check if worker has been idle for too long without submitting shares.
 * If elapsed time exceeds 2 * target_interval without shares, reduces difficulty.
 * Returns true if state->next_diff was adjusted downward.
 */
bool vardiff_check_idle(const vardiff_config_t *cfg, vardiff_state_t *state, time_t now);

#endif /* VARDIFF_H_ */
