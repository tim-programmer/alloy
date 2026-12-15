// Owns the state of the filters, as a global and as a member of a larger
// struct, and calls the Alloy definitions. Exits with 0 if they are right.
#include "filters.h"
#include <stdio.h>

static halfband_state_t halfband;

static struct meter {
    uint32_t id;
    channel_t channel;
    halfband_state_t filter;
    uint32_t guard;
} meter = {.id = 7, .guard = 0x5a5a5a5a};

#define CHECK(condition)                                                       \
    if (!(condition)) {                                                        \
        printf("failed: %s\n", #condition);                                    \
        return 1;                                                              \
    }

int main(void) {
    static const int16_t input[] = {10, 20, -4, 8, 100, -100};
    int16_t out = 0;
    int outputs = 0;
    halfband_reset(&halfband);
    for (unsigned i = 0; i < sizeof input / sizeof input[0]; ++i)
        outputs += halfband_step(&halfband, input[i], &out);
    CHECK(outputs == 3 && out == 0);
    CHECK(halfband.t == 6 && halfband.shift_phase == 0);
    CHECK(halfband.eighth_shifts == 3 && halfband.re_im[1] == 20);

    sample_t sample = {3, -4};
    int32_t power = 0;
    for (int i = 0; i < 10; ++i)
        power = channel_update(&meter.channel, &sample);
    CHECK(power == 250 && meter.channel.tally.total == 250);
    CHECK(meter.channel.tally.flag == 1);
    CHECK(meter.channel.last.re == 3 && meter.channel.last.im == -4);
    CHECK(meter.channel.history.count == 10);
    CHECK(meter.channel.history.values[9 % HISTORY_LENGTH] == 25);

    halfband_step(&meter.filter, 30, &out);
    CHECK(meter.filter.t == 1 && meter.filter.re_im[0] == 30);
    CHECK(meter.id == 7 && meter.guard == 0x5a5a5a5a);
    puts("ok");
    return 0;
}
