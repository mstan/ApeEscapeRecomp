#include "cpu_state.h"
#include "mod_plugins.h"

#include <stdint.h>

/* Analog Run Fix.
 *
 * SCUS-94423 measures the left stick as (x*x + y*y) / 128, takes 21 off and
 * scales the rest to 0..127 (0x80013694). Spike's action table (0x8012A6CC)
 * enters the run at 125 (0x80065284) and drops to the jog at 1..123
 * (0x800652B4). 126 of 127 stick units already reads 123, so the run needs a
 * complete circle. The DualShock overshoots that circle in every direction;
 * current sticks stop on it, and off the four axis stops usually just short.
 *
 * 0x80060BD0 copies the pad state into the player's input block once per
 * update. Give that copy the rim margin the game relies on: values from
 * APE_FULL_TILT up are full tilt and the jog band below it stays continuous.
 * The walk band, the direction, the right stick and the shared pad state
 * (menus, camera, gadgets) are not touched. */
enum {
    APE_COPY_LEFT_CLASS = 0x80060C20, /* sh a1, 0x5C(s4) */
    APE_COPY_LEFT_CLASS_WORD = 0xA685005C,
    APE_PLAYER_MODE = 0x800F44A0,
    APE_JOG = 0x47,        /* game's walk/jog boundary */
    APE_RUN = 0x7D,        /* game's jog/run boundary */
    APE_FULL_TILT = 85,    /* 85% of stick travel */
    APE_MAX = 127
};

/* The modes that 0x80060F80 sends to Spike's own update. The others (1-3, 5-8,
 * 10, 12, 13) are vehicles and scripted scenes with their own stick handling. */
static int ape_mode_is_spike(uint32_t mode) {
    return mode == 0 || mode == 4 || mode == 9 || mode == 11 || mode > 13;
}

static void ape_analog_run(CPUState* cpu, uint32_t address) {
    const uint32_t stock = cpu->gpr[9]; /* t1: magnitude, stored at +0x64 */
    uint32_t magnitude;
    if (address != APE_COPY_LEFT_CLASS || stock <= APE_JOG || stock >= APE_MAX ||
        !ape_mode_is_spike(psx_mod_read_half(APE_PLAYER_MODE)))
        return;
    magnitude = stock >= APE_FULL_TILT ? APE_MAX
        : APE_JOG + (stock - APE_JOG) * (APE_MAX - APE_JOG) /
                        (APE_FULL_TILT - APE_JOG);
    cpu->gpr[9] = magnitude;
    if (magnitude >= APE_RUN && cpu->gpr[5] == 4) /* a1: jog class -> run class */
        cpu->gpr[5] = 8;
    psx_mod_counter_add("ape.analog-run.adjusted", 1);
}

PSX_MOD_CONSTRUCTOR(ape_register_analog_run) {
    (void)psx_mod_register_instruction_plugin("ape.fix.analog-run",
        APE_COPY_LEFT_CLASS, APE_COPY_LEFT_CLASS_WORD, ape_analog_run);
}
