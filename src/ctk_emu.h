#ifndef CTK_EMU_H
#define CTK_EMU_H

#include <stdbool.h>
#include <stdint.h>
#include <unicorn/unicorn.h>

#define CTK_ROM_SIZE 0x200000u

typedef void (*ctk_1ffe_write_fn)(void *user, uint32_t off, unsigned size, uint64_t val);
typedef uint64_t (*ctk_1fff_read_fn)(void *user, uint32_t off, unsigned size);
typedef void (*ctk_1fff_write_fn)(void *user, uint32_t off, unsigned size, uint64_t val);
typedef void (*ctk_irq_save_fn)(void *user, uint8_t *buf);
typedef void (*ctk_irq_restore_fn)(void *user, const uint8_t *buf);

typedef struct CtkEmuConfig {
    bool audio_mmio;
    ctk_1ffe_write_fn on_1ffe_write;
    ctk_1fff_read_fn on_1fff_read;
    ctk_1fff_write_fn on_1fff_write;
    ctk_irq_save_fn on_irq_save;
    ctk_irq_restore_fn on_irq_restore;
    void *user;
} CtkEmuConfig;

typedef struct CtkEmu {
    uc_engine *uc;
    const uint8_t *rom;
    uint8_t *low_rom_hi;
    uint8_t low64k[0x10000];
    uint8_t sram0[0x10000];
    uint8_t dsp_ram[0x1000];
    uint8_t io_1fff[0x1000];
    uint8_t io_2a003[0x1000];

    uint32_t vic_en, vic_raw, vic_sel, vic_def;
    uint32_t vic_vect[16], vic_ctl[16];

    bool ram_on;
    bool fast_delay;
    bool midi_hit;
    bool count_mode;
    bool count_irq23_diag;

    double irq23_hz;
    double acc22;
    double acc23;
    uint64_t cur_t;
    uint32_t diag_irq23_req;
    uint32_t diag_irq23_ran;

    CtkEmuConfig cfg;
} CtkEmu;

uint8_t *ctk_load_rom(const char *rom_path, const char *argv0);
CtkEmu *ctk_emu_create(const uint8_t *rom, const CtkEmuConfig *cfg);
void ctk_emu_destroy(CtkEmu *e);
void ctk_emu_boot(CtkEmu *e, int settle_ticks);
void ctk_emu_trigger_irq(CtkEmu *e, int bit);
void ctk_emu_drain_main(CtkEmu *e);
void ctk_emu_step_tick(CtkEmu *e);
uint32_t ctk_emu_call_thumb(CtkEmu *e, uint32_t addr, uint32_t r0, uint32_t r1, uint32_t r2, uint32_t r3);
void ctk_emu_send_usb4(CtkEmu *e, const uint8_t pkt[4]);
uint32_t ctk_emu_rb_used(const CtkEmu *e, uint32_t ptr_addr);

int ctk_mkdir_p(const char *path);
double ctk_now_sec(void);

static inline uint8_t ctk_sram_u8(const CtkEmu *e, uint32_t addr) {
    return e->low64k[addr & 0xFFFFu];
}

static inline uint16_t ctk_sram_u16(const CtkEmu *e, uint32_t addr) {
    uint32_t a = addr & 0xFFFEu;
    return (uint16_t)e->low64k[a] | ((uint16_t)e->low64k[a + 1u] << 8);
}

static inline uint32_t ctk_sram_u32(const CtkEmu *e, uint32_t addr) {
    uint32_t a = addr & 0xFFFCu;
    return (uint32_t)e->low64k[a]
         | ((uint32_t)e->low64k[a + 1u] << 8)
         | ((uint32_t)e->low64k[a + 2u] << 16)
         | ((uint32_t)e->low64k[a + 3u] << 24);
}

static inline uint16_t ctk_rom_u16(const uint8_t *rom, uint32_t off) {
    return (uint16_t)rom[off] | ((uint16_t)rom[off + 1u] << 8);
}

static inline uint32_t ctk_rom_u32(const uint8_t *rom, uint32_t off) {
    return (uint32_t)rom[off]
         | ((uint32_t)rom[off + 1u] << 8)
         | ((uint32_t)rom[off + 2u] << 16)
         | ((uint32_t)rom[off + 3u] << 24);
}

#endif