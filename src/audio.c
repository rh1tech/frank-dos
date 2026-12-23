/*
 * FRANK DOS — the sound devices' mix to frank-sdk's audio.
 *
 * A timer of core 1's own calls audio_mix_frame at 44.1 kHz: the devices
 * are sampled at the time each sample is due (the PC speaker is the PIT's
 * output as it is then), and the frame goes into frank_audio's ring, which
 * the I2S DAC or HDMI drains at its rate.
 *
 * Copyright (c) 2026 Mikhail Matveev <xtreme@rh1.tech>
 * SPDX-License-Identifier: MIT
 */
#include "audio.h"

#include "pico.h"
#include "pico/time.h"
#include "frank/audio.h"

#include "pc.h"
#include "adlib.h"
#include "sb16.h"
#include "pcspk.h"
#include "sn76489.h"
#include "dss.h"

volatile uint32_t audio_frames_heard;   /* frames mixed that were not silence (~C audio~) */
static volatile uint8_t shift = 16;     /* a right shift on the mix: 16 is silence */
static uint8_t level = 16;              /* the volume asked (0..16) */
static bool enabled;
static int out_used = -1;

static void apply(void) { shift = enabled ? (uint8_t)(16 - level) : 16; }

void audio_set_volume(uint8_t vol) {
    level = vol > 16 ? 16 : vol;
    apply();
}

uint8_t audio_get_volume(void) { return level; }

void audio_set_enabled(bool on) {
    enabled = on;
    apply();
}

void audio_init(int output) {
    /* the I2S DAC or HDMI, the other one where the board lacks it */
    frank_audio_out_t want = output == AUDIO_OUTPUT_HDMI ? FRANK_AUDIO_HDMI : FRANK_AUDIO_I2S;
    if (!frank_audio_available(want)) want = want == FRANK_AUDIO_HDMI ? FRANK_AUDIO_I2S : FRANK_AUDIO_HDMI;
    out_used = frank_audio_available(want) ? frank_audio_init(want, SOUND_FREQUENCY) : -1;
    if (out_used < 0 && want != FRANK_AUDIO_HDMI && frank_audio_available(FRANK_AUDIO_HDMI))
        out_used = frank_audio_init(FRANK_AUDIO_HDMI, SOUND_FREQUENCY);
}

/* another output while the machine runs (core 0): core 1's mixer waits */
static volatile bool switching;
void audio_set_output(int output) {
    if (out_used >= 0) {
        switching = true;
        sleep_us(100);          /* (a frame being mixed is done) */
        frank_audio_switch(FRANK_AUDIO_HDMI, SOUND_FREQUENCY);  /* (the old output's pins let go) */
    }
    audio_init(output);
    switching = false;
}

const char *audio_output_name(void) { return out_used < 0 ? "None" : frank_audio_name(); }

static inline int16_t clip16(int v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }

void __not_in_flash_func(audio_mix_frame)(void *opaque) {
    static uint32_t dss_phase;
    static int dss_v;
    PC *pc = opaque;
    if (switching) return;
    /* the Disney Sound Source plays at its own 7 kHz: 7000/44100 by phase */
    if (pc->dss_enabled) {
        dss_phase += 7000;
        if (dss_phase >= 44100) {
            dss_phase -= 44100;
            dss_v = dss_sample();
        }
    }
    int r_v = 0, l_v = 0;
    if (pc->pcspk_enabled && pcspk_sample(pc->pcspk)) {
        r_v += 12000;
        l_v += 12000;
    }
    if (pc->covox_enabled && pc->covox_sample) {
        const int16_t sample = ((int16_t)pc->covox_sample - 127) << 8;
        r_v += sample;
        l_v += sample;
    }
    if (pc->tandy_enabled) {
        const int16_t sample = sn76489_sample();
        r_v += sample;
        l_v += sample;
    }
    if (pc->mpu401_enabled) {
        const int16_t sample = midi_sample();
        r_v += sample;
        l_v += sample;
    }
    if (pc->adlib_enabled) {
        const int16_t sample = adlib_getsample(pc->adlib);
        r_v += sample;
        l_v += sample;
    }
    if (pc->sb16_enabled) sb16_getsample(pc->sb16, &r_v, &l_v);
    r_v += dss_v;
    l_v += dss_v;
    const uint8_t s = shift;
    const uint32_t frame = s >= 16 ? 0
                                   : (uint16_t)(clip16(l_v) >> s) | (uint32_t)(uint16_t)(clip16(r_v) >> s) << 16;
    if (frame) audio_frames_heard++;
    frank_audio_write(&frame, 1);
}
