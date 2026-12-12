/* A trapped front end must cost the device samples, not time.
 *
 * Two arms, one process each (the switch is read once):
 *
 *   RECOMP_APU_TRAP_SILENCE=1  the fill: every trapped frame emits a slice,
 *                              advances the frame counter and charges the
 *                              pacer, so the queue is fed through a trap.
 *   RECOMP_APU_TRAP_SILENCE=0  the negative control: the same passes emit and
 *                              advance nothing, which is what the port did
 *                              before this change. Without the control the on
 *                              arm proves nothing.
 *
 * The numbers are the whole argument: 64 trapped frames are 8 EP periods
 * (256 samples each) and 42,664 us of pacer credit -- the same credit 64
 * rendered frames would have spent. An unrendered frame that spends nothing
 * is time the device never got back.
 *
 * Run with: ctest --test-dir <build> -R apu_trap_silence */
#include "apu_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

#define TRAP_FRAMES 64
#define FRAME_US    (EP_FRAME_US / 8)   /* 666 us of pacer credit per frame */
#define TRAP_CREDIT_US ((int64_t)(TRAP_FRAMES / 8) * EP_FRAME_US)
#define PERIOD_SAMPLES (NUM_SAMPLES_PER_FRAME * 8)

static int failures;

static void check(const char *what, long long got, long long want)
{
    if (got != want) {
        fprintf(stderr, "FAIL: %s = %lld, want %lld\n", what, got, want);
        failures++;
    }
}

static int frame_buf_is_silent(const MCPXAPUState *d)
{
    int i;

    for (i = 0; i < PERIOD_SAMPLES; i++)
        if (d->monitor.frame_buf[i][0] || d->monitor.frame_buf[i][1])
            return 0;
    return 1;
}

int main(void)
{
    const char *e = getenv("RECOMP_APU_TRAP_SILENCE");
    const int on = e && *e && *e != '0';
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(*d));
    int64_t now = 1000000;
    int i, kind;

    if (!d) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }

    d->pace_frames = true;
    d->pace_span_us = EP_FRAME_US;

    /* Front end running (any non-OFF sequencer mode) and trapped, which is
     * what a voice idle under FETFORCE1 looks like to the frame thread. */
    d->regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE;   /* nonzero: not OFF */
    d->regs[NV_PAPU_FECTL] = NV_PAPU_FECTL_FEMETHMODE_TRAPPED;

    for (i = 0; i < TRAP_FRAMES; i++) {
        now += FRAME_US;
        kind = mcpx_apu_frame_pass(d, now);
        if (kind != APU_FRAME_TRAPPED) {
            fprintf(stderr, "FAIL: pass %d classified %d, want trapped\n", i, kind);
            failures++;
            break;
        }
    }

    check("frames trapped", (long long)apu_audio_counters.trapped, TRAP_FRAMES);
    check("frames rendered", (long long)apu_audio_counters.render, 0);
    check("frames silent", (long long)apu_audio_counters.silent, on ? TRAP_FRAMES : 0);
    check("periods built", (long long)apu_audio_counters.periods,
          on ? TRAP_FRAMES / 8 : 0);
    check("ep_frame_div", (long long)d->ep_frame_div, on ? TRAP_FRAMES : 0);
    check("pacer credit us", (long long)d->next_frame_time_us,
          on ? (long long)TRAP_CREDIT_US : 0);
    if (on && !frame_buf_is_silent(d)) {
        fprintf(stderr, "FAIL: the filled period carried signal\n");
        failures++;
    }

    /* Into the lightweight branch: the period gate still counts eight frames,
     * so the fill left the boundary where a rendered frame would have put it. */
    d->regs[NV_PAPU_FECTL] = 0;
    d->regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_OFF;
    d->seq_ran = false;
    for (i = 0; i < 8; i++) {
        now += FRAME_US;
        mcpx_apu_frame_pass(d, now);
    }
    check("frames light", (long long)apu_audio_counters.light, 8);
    check("periods after light", (long long)apu_audio_counters.periods,
          on ? TRAP_FRAMES / 8 + 1 : 1);
    check("ep_frame_div after light", (long long)d->ep_frame_div,
          on ? TRAP_FRAMES + 8 : 8);

    /* The sequencer hold is the same defect by another name: DirectSound's
     * SSL restart stops SECTL for a few hundred microseconds. */
    d->regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE_OFF;
    d->seq_ran = true;
    d->seq_off = false;
    d->ep_frame_div = 0;
    now += 1000;
    kind = mcpx_apu_frame_pass(d, now);
    check("held kind", kind, APU_FRAME_HELD);
    check("frames held", (long long)apu_audio_counters.held, 1);
    check("held emits", (long long)apu_audio_counters.silent,
          on ? TRAP_FRAMES + 1 : 0);

    free(d);

    if (failures) {
        fprintf(stderr, "%d failure(s) with the fill %s\n", failures, on ? "on" : "off");
        return 1;
    }
    printf("PASS: fill %s, %d trapped frames -> %s\n",
           on ? "on" : "off",
           TRAP_FRAMES,
           on ? "8 silent periods and 42664 us of pacer credit"
              : "no periods and no pacer credit (the hole)");
    return 0;
}
