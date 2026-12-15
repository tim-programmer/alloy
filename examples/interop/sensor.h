#include <stdint.h>
int32_t calibrate(int16_t sample, uint8_t channel);
void adjust(int32_t *sample);
// The last readings, oldest first. Sets *count to how many there are.
const int16_t *history(uint32_t *count);
