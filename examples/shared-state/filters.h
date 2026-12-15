// The filters of a meter. C code owns their state, and filters.alloy defines
// the functions.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "sample.h"

// The build defines it with -D HISTORY_LENGTH=8.
#ifndef HISTORY_LENGTH
#error "HISTORY_LENGTH is not defined"
#endif

typedef struct halfband_state {
    uint8_t eighth_shifts;
    uint8_t shift_phase;
    uint16_t t;
    int32_t re_im[HALFBAND_ACCUMULATORS];
} halfband_state_t;

typedef struct history {
    uint32_t count;
    int32_t values[HISTORY_LENGTH];
} history_t;

// Three bytes of padding follow flag.
typedef struct tally {
    uint8_t flag;
    int32_t total;
} tally_t;

typedef struct channel {
    sample_t last;
    tally_t tally;
    history_t history;
} channel_t;

void halfband_reset(halfband_state_t *state);
// Takes one sample, and gives the mean of each pair at half the rate.
bool halfband_step(halfband_state_t *state, int16_t sample, int16_t *out);
void history_push(history_t *history, int32_t value);
// Returns the power of all samples so far.
int32_t channel_update(channel_t *channel, const sample_t *sample);
