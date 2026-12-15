#include "sensor.h"
int32_t calibrate(int16_t sample, uint8_t channel) {
    return sample + channel;
}
void adjust(int32_t *sample) { *sample += 1; }

static const int16_t readings[] = {12, -3, 7, 20};
const int16_t *history(uint32_t *count) {
    *count = sizeof readings / sizeof readings[0];
    return readings;
}
