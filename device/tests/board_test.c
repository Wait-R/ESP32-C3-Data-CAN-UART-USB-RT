// Run the production sample/filter/poll path with deterministic ADC results.
#define main protocol_main
#include "nodes.c"
#undef main

enum { ESP_OK, BUTTON, NTC, adc, calibration };
enum { VALID, READ_FAILED, CALIBRATION_FAILED, OPEN, SHORTED };
static unsigned fault, reads, conversions;

static int gpio_get_level(int pin)
{
    assert(pin == BUTTON);
    return 1;
}

static int adc_oneshot_read(int unit, int channel, int *raw)
{
    assert(unit == adc && channel == NTC);
    if (++reads == 5 && fault == READ_FAILED)
        return -1;
    // A spike on each side of the range must not override the median.
    *raw = reads == 1 || fault == OPEN ? 4095 : reads == 9 || fault == SHORTED ? 4 : 1800;
    return ESP_OK;
}

static int adc_cali_raw_to_voltage(int handle, int raw, int *mv)
{
    assert(handle == calibration && raw == 1800);
    ++conversions;
    if (fault == CALIBRATION_FAILED)
        return -1;
    *mv = 1320;
    return ESP_OK;
}

#define C3_BOARD_TEST
#include "../main/board.c"

static void sample(unsigned failure)
{
    fault = failure;
    reads = conversions = 0;
    run(C3_NTC_SAMPLE_MS);
    board_poll(now);
    assert(reads == (fault == READ_FAILED ? 5u : 9u));
    assert(conversions == (fault == VALID || fault == CALIBRATION_FAILED));
    if (fault == VALID)
        assert(g.temp == 250 && !g.sensor);
    else {
        unsigned sensor = fault == OPEN ? OPEN_NTC : fault == SHORTED ? SHORT_NTC : IO_ERROR;
        assert(g.temp == INT16_MIN && g.sensor == sensor && !g.cooling);
        assert(g.hot && c3_paused());
    }
}

int main(void)
{
    fresh_pair();
    online = 1;
    for (unsigned failure = READ_FAILED; failure <= SHORTED; ++failure) {
        c3_temperature(180, now);
        int16_t peak = g.stats.peak;
        unsigned errors = g.stats.errors;
        sample(VALID);
        assert(g.cooling);
        for (unsigned i = 0; i < 20; ++i)
            sample(failure);
        assert(g.stats.errors - errors == (failure <= CALIBRATION_FAILED ? 20u : 0u));
        assert(g.stats.peak == peak);
        for (unsigned i = 0; i < 2; ++i) {
            for (unsigned t = 0; t < 5000; t += C3_NTC_SAMPLE_MS) {
                sample(VALID);
                assert(g.cooling && g.hot && c3_paused());
            }
            if (!i)
                sample(failure); // A single fault at the deadline also resets the timer.
        }
        sample(VALID);
        assert(!g.hot && !c3_paused() && g.stats.history[0] == COOL);
    }
    puts("PASS board ADC read and calibration failures, open/short, intermittent samples and full cooldown");
    return 0;
}
