/* Draw distance for the run levels of Hercules (issue #22).
 *
 * Levels 2, 8 and 10 (ENGINE3: Hercules runs into the screen) draw the track
 * a fixed number of 128-unit segments ahead: D_800670D7 (signed byte), set at
 * the level start (16; 24 in level 2, 14 in level 10, 0x800559F4..0x80055A50)
 * and read only by the track drawer's caller func_80041E24 (plus the 0..5 of
 * D_800670D8). The segments are scenery only -- func_80042368 draws each
 * segment's polygons and props, nothing spawns or moves from it -- so a larger
 * value changes the picture, not the game.
 *
 * What stops the game from drawing further is its primitive buffer: one heap
 * block of two halves (D_80068348; half = D_800619D4[level] * 40 bytes, 80 KB
 * in all three levels), the write pointer D_80068354 set to a half at every
 * frame start (func_8003FD34; func_80038B4C at the level start). There is no end check:
 * more segments run the second half into the ordering table allocated right
 * after it and the GPU list loops (level 8 froze at 32 segments, level 10 at
 * 48). So the mod gives the frame its own, larger halves in the GPU-DMA
 * aperture (psx_mod_alloc_gpu_dma_memory) by changing the register those two stores write. The
 * game's own pointers stay untouched -- the block is still freed at the level
 * end, and a savestate never keeps an aperture address beyond the current
 * frame -- and only then multiplies the segment count.
 *
 * Measured (German disc, debug server): level 8 at 96 segments filled at most
 * 213 KB of a frame. A guard takes segments back while a frame uses more than
 * three quarters of a half.
 */
#include <stdlib.h>
#include "mod_plugins.h"
#include "cpu_state.h"
#include "hercules_addrs.h" /* per PAL version, hercules/tools/port_version.py */

#define REG_A0 4
#define REG_A2 6
#define HALF_BYTES (512u * 1024u)
#define GUARD_BYTES (HALF_BYTES / 4u * 3u)
#define MAX_SEGS 96

static uint32_t s_arena;       /* two halves of HALF_BYTES, 0 = off */
static int s_factor = 2;
static int s_game_segs;        /* the level's own value, 0 = none seen */
static int s_set_segs;         /* what we wrote */
static int s_cap = MAX_SEGS;   /* lowered by the guard for this level */

static int engine3_loaded(void) {
    return psx_mod_read_word(HERC_E3_DECODE_SITE) == HERC_E3_DECODE_WORD;
}

static uint8_t read_byte(uint32_t address) {
    return (uint8_t)(psx_mod_read_word(address & ~3u) >> (8u * (address & 3u)));
}

/* The values the levels set (0x800559F4..0x80055A50, same in all five
 * releases); 0 for a level not listed. */
static int level_segs(uint8_t level) {
    switch (level) {
    case 2: return 24;
    case 8: return 16;
    case 10: return 14;
    default: return 0;
    }
}

/* Both stores take the buffer base (first half) or base + half and point the
 * frame at the matching half of the arena: sw a2, D_80068354 at the level
 * start (func_80038B4C) and sw a0, 0x31F8(gp) every frame (func_8003FD34; the
 * drawers carry that pointer on into D_80068354). */
static uint32_t to_arena(uint32_t game_half) {
    const uint32_t base = psx_mod_read_word(HERC_E3_PRIM_BASE);
    return s_arena + (game_half == base ? 0u : HALF_BYTES);
}

static void on_prim_reset(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (s_arena) cpu->gpr[REG_A2] = to_arena(cpu->gpr[REG_A2]);
}

static void on_prim_frame(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (s_arena) cpu->gpr[REG_A0] = to_arena(cpu->gpr[REG_A0]);
}

static void on_vblank(void) {
    if (!s_arena) return;
    if (!engine3_loaded()) { s_game_segs = 0; s_set_segs = 0; s_cap = MAX_SEGS; return; }
    const int now = (int8_t)read_byte(HERC_E3_DRAW_SEGS);
    if (now <= 0) return;
    /* The level's own value: from the table where known, since a savestate
     * made with the mod holds an already multiplied one. */
    const int own = level_segs(read_byte(HERC_LEVEL));
    if (now != s_set_segs || (own && own != s_game_segs)) {   /* the level (re)started */
        s_game_segs = own ? own : now;
        s_cap = MAX_SEGS;
    }
    const uint32_t ptr = psx_mod_read_word(HERC_E3_PRIM_PTR);
    /* fill of the half the pointer is in (either half: a savestate may change it) */
    if (ptr >= s_arena && ptr - s_arena < 2u * HALF_BYTES && (ptr - s_arena) % HALF_BYTES > GUARD_BYTES) {
        const int lower = s_set_segs - 4;
        s_cap = lower > s_game_segs ? lower : s_game_segs;
        psx_mod_counter_add("hercules.draw-distance.guard", 1);
    }
    int want = s_game_segs * s_factor;
    if (want > s_cap) want = s_cap;
    if (want < s_game_segs) want = s_game_segs;
    if (want != now) psx_mod_write_byte(HERC_E3_DRAW_SEGS, (uint8_t)want);
    s_set_segs = want;
}

/* Option "factor": 2 or 4 times the level's own distance. */
static void on_activate(void) {
    char v[8] = "";
    if (psx_mod_current_option_value("factor", v, sizeof(v))) {
        const int f = atoi(v);
        if (f >= 1 && f <= 8) s_factor = f;
    }
    s_arena = psx_mod_alloc_gpu_dma_memory(2u * HALF_BYTES, 16u);
    psx_mod_counter_add(s_arena ? "hercules.draw-distance.arena" : "hercules.draw-distance.no_arena", 1);
}

PSX_MOD_CONSTRUCTOR(hercules_register_draw_distance) {
    (void)psx_mod_register_activation_plugin("hercules.draw-distance", on_activate);
    (void)psx_mod_register_vblank_plugin("hercules.draw-distance", on_vblank);
    (void)psx_mod_register_instruction_plugin("hercules.draw-distance", HERC_E3_PRIM_RESET_SITE,
                                              HERC_E3_PRIM_RESET_WORD, on_prim_reset);
    (void)psx_mod_register_instruction_plugin("hercules.draw-distance", HERC_E3_PRIM_FRAME_SITE,
                                              HERC_E3_PRIM_FRAME_WORD, on_prim_frame);
}
