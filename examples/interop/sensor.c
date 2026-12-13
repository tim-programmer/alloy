#include "sensor.h"
int32_t calibrate(int16_t sample, uint8_t channel) {
    return sample + channel;
}
void adjust(int32_t *sample) { *sample += 1; }
