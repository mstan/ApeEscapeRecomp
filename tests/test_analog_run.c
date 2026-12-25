#include "cpu_state.h"
#include "mod_plugins.h"
#include "psx_stick.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static PSXModFunctionEntryCallback hook;
static uint16_t mode;

int psx_mod_register_instruction_plugin(const char* id, uint32_t pc,
        uint32_t expected, PSXModFunctionEntryCallback callback) {
    assert(strcmp(id, "ape.fix.analog-run") == 0);
    assert(pc == 0x80060C20u && expected == 0xA685005Cu && !hook);
    hook = callback;
    return 1;
}
uint16_t psx_mod_read_half(uint32_t address) {
    assert(address == 0x800F44A0u);
    return mode;
}
void psx_mod_counter_add(const char* name, uint32_t delta) {
    assert(strcmp(name, "ape.analog-run.adjusted") == 0 && delta == 1);
}

/* 0x80013850: the game's own magnitude classes. */
static uint32_t stock_class(uint32_t m) {
    return m == 0 ? 0 : m < 0x47 ? 2 : m < 0x7D ? 4 : 8;
}
/* Runs the hook and proves only a1 (class) and t1 (magnitude) can change. */
static uint32_t apply(uint32_t stock, uint32_t pc, uint32_t* cls) {
    CPUState cpu, before;
    memset(&cpu, 0xA5, sizeof cpu);
    cpu.gpr[5] = stock_class(stock);
    cpu.gpr[9] = stock;
    before = cpu;
    hook(&cpu, pc);
    before.gpr[5] = cpu.gpr[5];
    before.gpr[9] = cpu.gpr[9];
    assert(memcmp(&before, &cpu, sizeof cpu) == 0);
    if (cls) *cls = cpu.gpr[5];
    return cpu.gpr[9];
}
/* 0x800135B8..0x800136F8 and 0x800301E0, checked against the running game. */
static uint32_t magnitude(uint8_t bx, uint8_t by) {
    const int x = bx - 128, y = 127 - by;
    const int squared = (x * x + y * y) / 128;
    const int m = squared < 21 ? 0 : (squared - 21) * 127 / 106;
    return m > 127 ? 127u : (uint32_t)m;
}
/* Host stick -> engine bytes (game.toml deadzones) -> game magnitude. */
static uint32_t game_magnitude(double degrees, double radius) {
    const double a = degrees * acos(-1.0) / 180.0;
    uint8_t bx, by;
    psx_stick_to_dualshock((int16_t)lround(cos(a) * radius * 32767.0),
        (int16_t)lround(sin(a) * radius * 32767.0), 3277, 5376, &bx, &by);
    return magnitude(bx, by);
}

int main(void) {
    static const uint16_t vehicle[] = {1, 2, 3, 5, 6, 7, 8, 10, 12, 13};
    static const uint16_t on_foot[] = {0, 4, 9, 11};
    uint32_t m, cls, last;
    unsigned i;
    int d, stock_drops = 0;
    assert(hook);
    /* Values read from the running game (S+0x180) for exact pad bytes. */
    assert(magnitude(128, 0) == 125 && magnitude(128, 1) == 123);
    assert(magnitude(128, 25) == 71 && magnitude(128, 26) == 69);
    assert(magnitude(238, 64) == 124 && magnitude(218, 37) == 125);
    assert(magnitude(210, 45) == 100 && magnitude(255, 0) == 127);
    for (i = 0; i < sizeof on_foot / sizeof *on_foot; ++i) {
        mode = on_foot[i];
        for (m = 0, last = 0; m <= 127; ++m) {
            const uint32_t out = apply(m, 0x80060C20u, &cls);
            assert(cls == stock_class(out)); /* the pair always agrees */
            assert(out >= last && out >= m && out <= 127);
            if (m <= 0x47) assert(out == m); /* walking is untouched */
            if (m < 84) assert(cls == stock_class(m)); /* jog stays a jog */
            if (m >= 85) assert(out == 127 && cls == 8);
            assert(apply(m, 0x80060C24u, &cls) == m && cls == stock_class(m));
            last = out;
        }
    }
    for (i = 0; i < sizeof vehicle / sizeof *vehicle; ++i) {
        mode = vehicle[i];
        for (m = 0; m <= 127; ++m)
            assert(apply(m, 0x80060C20u, &cls) == m && cls == stock_class(m));
    }
    mode = 0;
    for (d = 0; d < 360; ++d) {
        /* A stick that ends 5-15% short of the circle never runs in stock. */
        for (i = 85; i <= 100; i += 5) {
            m = game_magnitude(d, i / 100.0);
            if (i < 100) stock_drops += stock_class(m) != 8;
            assert(apply(m, 0x80060C20u, &cls) == 127 && cls == 8);
        }
        /* Light tilt still walks, at the stock speed. */
        for (i = 40; i <= 75; i += 5) {
            m = game_magnitude(d, i / 100.0);
            assert(apply(m, 0x80060C20u, &cls) == m && cls == 2);
        }
    }
    assert(stock_drops == 3 * 360);
    puts("Analog run: full tilt runs in every direction; walk and vehicles unchanged");
    return 0;
}
