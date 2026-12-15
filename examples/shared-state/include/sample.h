// Found through -I include, as a build gives its include path.
#pragma once
#include <stdint.h>

#define HALFBAND_ACCUMULATORS 12

// One complex sample.
typedef struct sample {
    int16_t re;
    int16_t im;
} sample_t;
