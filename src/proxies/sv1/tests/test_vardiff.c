#include "vardiff.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <math.h>

static void test_vardiff_fast_miner_convergence(void)
{
    printf("Running test_vardiff_fast_miner_convergence...\n");

    vardiff_config_t cfg;
    vardiff_default_config(&cfg);
    cfg.target_share_time_sec = 15.0;
    cfg.retarget_interval_sec = 30.0;
    cfg.min_difficulty = 100.0;
    cfg.max_difficulty = 1000000.0;

    vardiff_state_t state;
    vardiff_init_state(&cfg, &state, 100.0);

    time_t sim_time = 1000000;

    // Simulate a high-speed miner submitting every 3 seconds for 5 retarget intervals
    for (int interval = 0; interval < 5; interval++) {
        for (int s = 0; s < 10; s++) { // 10 shares in 30 seconds = 3s per share
            sim_time += 3;
            vardiff_record_share(&cfg, &state, sim_time);
        }
    }

    // Difficulty should have scaled up significantly from initial 100.0
    printf("  Initial diff: 100.0, Final converged diff: %.2f\n", state.current_diff);
    assert(state.current_diff > 500.0);
    printf("test_vardiff_fast_miner_convergence PASSED!\n");
}

static void test_vardiff_slow_miner_convergence(void)
{
    printf("Running test_vardiff_slow_miner_convergence...\n");

    vardiff_config_t cfg;
    vardiff_default_config(&cfg);
    cfg.target_share_time_sec = 15.0;
    cfg.retarget_interval_sec = 30.0;
    cfg.min_difficulty = 10.0;
    cfg.max_difficulty = 1000000.0;

    vardiff_state_t state;
    vardiff_init_state(&cfg, &state, 1000.0);

    time_t sim_time = 1000000;

    // Simulate a slow miner submitting only 1 share every 60 seconds
    for (int interval = 0; interval < 4; interval++) {
        sim_time += 60;
        vardiff_record_share(&cfg, &state, sim_time);
    }

    printf("  Initial diff: 1000.0, Final lowered diff: %.2f\n", state.current_diff);
    assert(state.current_diff < 500.0);
    printf("test_vardiff_slow_miner_convergence PASSED!\n");
}

static void test_vardiff_idle_timeout(void)
{
    printf("Running test_vardiff_idle_timeout...\n");

    vardiff_config_t cfg;
    vardiff_default_config(&cfg);
    cfg.min_difficulty = 100.0;
    cfg.retarget_interval_sec = 30.0;

    vardiff_state_t state;
    vardiff_init_state(&cfg, &state, 1000.0);

    time_t sim_time = 1000000;
    vardiff_record_share(&cfg, &state, sim_time);

    // Idle for 70 seconds (> 2 * retarget_interval_sec)
    sim_time += 70;
    bool adjusted = vardiff_check_idle(&cfg, &state, sim_time);
    assert(adjusted == true);
    assert(state.current_diff < 1000.0);
    printf("  Idle retarget adjusted diff to %.2f\n", state.current_diff);
    printf("test_vardiff_idle_timeout PASSED!\n");
}

int main(void)
{
    printf("=== Starting Vardiff Unit Tests ===\n");
    test_vardiff_fast_miner_convergence();
    test_vardiff_slow_miner_convergence();
    test_vardiff_idle_timeout();
    printf("=== All Vardiff Tests Passed Successfully! ===\n");
    return 0;
}
