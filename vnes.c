/*
 * VNES - an NES emulator that is displayed and controlled over VNC, with a
 *        QEMU-style command line and a QEMU-style (HMP-like) monitor that
 *        supports save states (savevm / loadvm / delvm / info snapshots).
 *
 * Build:  cc -O2 -o vnes vnes.c
 * Run:    ./vnes -drive file=game.nes -vnc :1 -monitor stdio
 *
 * Single file, no dependencies beyond libc.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <ctype.h>
#include <poll.h>
#include <pthread.h>
#include <dlfcn.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define VNES_VERSION "1.0.1"
#define FBW 256
#define FBH 240

static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void die(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "vnes: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static void logmsg(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "vnes: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t crc_tab[256];
static int crc_ready;
static uint32_t crc32_update(uint32_t crc, const void *buf, size_t n)
{
    if (!crc_ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_tab[i] = c;
        }
        crc_ready = 1;
    }
    const uint8_t *p = buf;
    crc = ~crc;
    while (n--)
        crc = crc_tab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* ------------------------------------------------------------------ */
/* Palette                                                              */
/* ------------------------------------------------------------------ */
static const uint32_t nes_rgb[64] = {
    0x7C7C7C, 0x0000FC, 0x0000BC, 0x4428BC, 0x940084, 0xA80020, 0xA81000, 0x881400,
    0x503000, 0x007800, 0x006800, 0x005800, 0x004058, 0x000000, 0x000000, 0x000000,
    0xBCBCBC, 0x0078F8, 0x0058F8, 0x6844FC, 0xD800CC, 0xE40058, 0xF83800, 0xE45C10,
    0xAC7C00, 0x00B800, 0x00A800, 0x00A844, 0x008888, 0x000000, 0x000000, 0x000000,
    0xF8F8F8, 0x3CBCFC, 0x6888FC, 0x9878F8, 0xF878F8, 0xF85898, 0xF87858, 0xFCA044,
    0xF8B800, 0xB8F818, 0x58D854, 0x58F898, 0x00E8D8, 0x787878, 0x000000, 0x000000,
    0xFCFCFC, 0xA4E4FC, 0xB8B8F8, 0xD8B8F8, 0xF8B8F8, 0xF8A4C0, 0xF0D0B0, 0xFCE0A8,
    0xF8D878, 0xD8F878, 0xB8F8B8, 0xB8F8D8, 0x00FCFC, 0xF8D8F8, 0x000000, 0x000000,
};

/* ------------------------------------------------------------------ */
/* Console state (everything here is saved by savevm)                   */
/* ------------------------------------------------------------------ */
enum { C_FLAG = 1, Z_FLAG = 2, I_FLAG = 4, D_FLAG = 8, B_FLAG = 0x10, U_FLAG = 0x20,
       V_FLAG = 0x40, N_FLAG = 0x80 };
enum { BTN_A = 1, BTN_B = 2, BTN_SELECT = 4, BTN_START = 8,
       BTN_UP = 16, BTN_DOWN = 32, BTN_LEFT = 64, BTN_RIGHT = 128 };

typedef struct {
    uint8_t en, duty, halt, cv, vol, sw_en, sw_per, sw_neg, sw_shift, sw_reload, sw_div;
    uint8_t seq, length, env_start, env_div, env_decay;
    uint16_t reload, timer;
} Pulse;

typedef struct {                       /* Konami VRC6 expansion audio */
    uint8_t vol[2], duty[2], mode[2], en[3], step[2], sstep, acc, rate, ctl;
    uint16_t period[3];
    int32_t timer[3];
} Vrc6;

typedef struct {                       /* Nintendo MMC5 (ExROM) */
    uint8_t prg_mode, chr_mode, ram_p1, ram_p2, exram_mode, nt_reg, fill_tile, fill_color;
    uint8_t prg_reg[5];                /* $5113-$5117 */
    uint8_t prg_isram[4];              /* CPU $8000-$FFFF slot is mapped to PRG-RAM */
    uint32_t prg_ramoff[5];            /* PRG-RAM offset for the four slots + $6000-$7FFF */
    uint8_t chr_lo[12];                /* $5120-$512B */
    uint8_t chr_hi, chr_last, chr_sel; /* $5130, last written CHR set (0 = A, 1 = B), set currently loaded into chr_off (2 = none) */
    uint32_t chr_a[8], chr_b[8];       /* chr_off tables for the sprite (A) and background (B) register sets */
    uint8_t split_ctl, split_scroll, split_bank;
    uint8_t irq_cmp, irq_en, irq_pend, in_frame, scan_cnt;
    uint8_t mul_a, mul_b, pcm_ctl, pcm, odd;
    uint8_t pl_en[2], pl_duty[2], pl_halt[2], pl_cv[2], pl_vol[2], pl_seq[2], pl_len[2];
    uint8_t pl_es[2], pl_ed[2], pl_edec[2];
    uint16_t pl_reload[2], pl_timer[2];
    uint32_t fc;
} Mmc5;

typedef struct {
    Pulse pl[2];
    uint8_t tri_en, tri_ctrl, tri_lin_val, tri_lin, tri_lin_reload, tri_len, tri_seq;
    uint16_t tri_reload, tri_timer;
    uint8_t no_en, no_halt, no_cv, no_vol, no_mode, no_len, no_env_start, no_env_div, no_env_decay;
    uint16_t no_lfsr, no_timer, no_period;
    uint8_t dmc_irq_en, dmc_loop, dmc_irq, dmc_level, dmc_buf, dmc_buf_empty, dmc_shift, dmc_bits, dmc_silence;
    uint16_t dmc_rate, dmc_timer, dmc_addr_reg, dmc_addr, dmc_len_reg, dmc_remaining;
    uint8_t fc_mode, fc_inhibit, frame_irq, odd;
    uint32_t fc;
} Apu;

typedef struct {
    /* CPU */
    uint16_t pc;
    uint8_t a, x, y, sp, p;
    uint8_t nmi_pending, cpu_bus, need_nmi, run_irq, br_quirk;
    uint32_t busv_t[8];
    uint8_t strobe_w, int_skip, fc_delay, fc_newv, vbl_sup, dma_halt, dma_dmc, dma_oam, dma_page, dma_dummy, dmc_delay;
    uint64_t cycles;
    uint8_t ram[2048];
    /* PPU */
    uint8_t ctrl, mask, status, oam_addr, w, fx, rdbuf, busv, odd, nmi_prev;
    uint16_t v, t;
    int32_t scan, dot;
    uint64_t frame;
    uint8_t nt[4096], pal[32], oam[256];
    uint8_t bg_lo[2], bg_hi[2], bg_pal[2];
    uint8_t spr_n, spr_zero;
    uint8_t spr_x[8], spr_attr[8], spr_lo[8], spr_hi[8];
    uint8_t fb[FBW * FBH];
    /* cartridge */
    uint8_t prg_ram[65536], chr_ram[16384];            /* PRG-RAM is 8 KiB except on the MMC5 (up to 64 KiB) */
    uint32_t prg_off[4], chr_off[8];
    uint8_t nt_map[4];
    uint8_t mmc[4], mmc_sh, mmc_cnt;
    uint8_t mr[32], mirq, a12_low, spr_a12[8], ppu_frac;     /* mapper registers, mapper IRQ line, A12 filter, sprite pattern table per slot */
    uint16_t mw[4];
    Vrc6 vrc6;
    Mmc5 mm5;
    /* joypads */
    uint8_t pad_shift[2], strobe;
    /* APU */
    Apu apu;
} Console;

static Console S;
static int frame_ready;

/* ROM (not part of the saved state) */
static uint8_t *rom_prg, *rom_chr;
static size_t prg_size, chr_size;
static int chr_is_ram, mapper_id, hdr_mirror, hdr_battery;
static uint32_t rom_crc;
static char rom_path[1024];

/* ------------------------------------------------------------------ */
/* Machine selection + Game Boy (DMG-01) state                          */
/* ------------------------------------------------------------------ */
enum { MACH_NES, MACH_GB, MACH_GBA };
static int machine = MACH_NES, machine_set;
static int gb_want;                           /* -machine dmg -> 1, -machine gbc -> 2, 0 = let the boot ROM size decide */

/* ------------------------------------------------------------------ */
/* Game Boy Advance: ARM7TDMI @ 16.78 MHz, 240x160 LCD                   */
/* ------------------------------------------------------------------ */
#define GA_FRAME_CYC (1232 * 228)
#define GA_CLK 16777216.0

static uint8_t ga_bios[16384];
static int ga_bios_loaded;
static char ga_bios_path[1024];
static uint32_t ga_bios_crc;
static uint8_t *ga_rom;
static size_t ga_rom_size, ga_rom_cap;
static int ga_save_type;                         /* 0 none/unknown(SRAM), 1 SRAM, 2 Flash 64K, 3 Flash 128K, 4 EEPROM */
static uint32_t ga_fb[240 * 160];
static const char *ga_save_names[] = {"none", "SRAM 32 KiB", "Flash 64 KiB", "Flash 128 KiB", "EEPROM"};

typedef struct {
    uint16_t reload, counter, ctl;
    uint32_t acc;
    uint8_t on;
} GaTimer;

typedef struct {
    uint32_t sad, dad, isrc, idst, icnt;
    uint16_t cnt, ctl;
    uint8_t on;
} GaDma;

typedef struct {
    /* CPU */
    uint32_t r[16];                              /* r[15] = address of the next instruction */
    uint32_t cpsr, spsr[6], r13b[6], r14b[6], fiq_b[5], usr_b[5];
    uint8_t halted, stopped, ime, seq, irq_line;
    uint32_t bios_last, openbus;
    uint64_t cycles;
    int32_t icyc;                                /* cycles of the instruction being executed */
    /* memory */
    uint8_t ewram[0x40000], iwram[0x8000], pal[0x400], vram[0x18000], oam[0x400];
    uint8_t io[0x400];
    uint8_t save[131072];
    /* interrupts / system */
    uint16_t ie, iflag, waitcnt, keycnt;
    uint8_t postflg;
    /* video */
    uint16_t vcount;
    int32_t lcyc;
    uint8_t hblank, vblank_flag, vmatch;
    int32_t bg2x, bg2y, bg3x, bg3y;              /* internal affine reference points */
    uint64_t frame;
    /* timers, DMA */
    GaTimer tm[4];
    GaDma dma[4];
    /* sound */
    uint8_t fifo[2][32];
    uint8_t fifo_n[2], fifo_rd[2];
    int8_t fifo_cur[2];
    double snd_phase, hp_in, hp_out;
    double ph[4], env[4], lfsr_ph;
    uint16_t lfsr;
    uint8_t ch_on[4], ch_vol[4], ch_env_cnt[4], ch_len[4];
    uint16_t ch_len_cnt[4];
    uint32_t sw_cnt;
    uint16_t sw_shadow;
    int32_t fs_cnt;
    uint8_t fs_step;
    uint8_t wave[2][16];
    /* flash / EEPROM */
    uint8_t fl_state, fl_cmd_mode, fl_bank, fl_id_mode, fl_erase, fl_write;
    uint8_t ee_state, ee_read_pos;
    uint16_t ee_bits;
    uint32_t ee_addr;
    uint8_t ee_buf[16];
    uint8_t ee_bitbuf[128];
    int ee_nbits, ee_size_bits;
} Gba;
static Gba GA;
static void ga_load_rom(const char *path);

/* NES region: NTSC (RP2A03 + RP2C02) or PAL (RP2A07 + RP2C07). Chosen once at start-up (nes_set_region), not saved. */
static int nes_pal, nes_region_set, nes_pal_opt, hdr_pal;
static int nes_lines = 262, nes_pre = 261;         /* scanlines per frame, pre-render line */
static double g_cpu_hz = 1789773.0;                /* CPU clock; also the rate the audio is resampled from */

/* what the VNC server / screendump show: 256x240 NES (64 colours) or 160x144 Game Boy (4 shades) */
static int g_fbw = 256, g_fbh = 240;
static const uint8_t *cur_fb;
static const uint32_t *cur_pal;
static const uint32_t *cur_fb32;                 /* direct colour frame buffer (Game Boy Advance); cur_fb is NULL then */
static double g_fps = 60.0988;          /* frames per second of the selected machine */
static uint64_t g_frame_ns = 16639267ULL;

typedef struct {
    uint8_t on, dac, len_en, duty, pos, vol, env_init, env_add, env_per, env_cnt;
    uint8_t sw_per, sw_neg, sw_shift, sw_en, sw_cnt, nz_short, wv_vol;
    uint16_t len, freq, sw_shadow, lfsr;
    int32_t timer;
} GbCh;

typedef struct {
    /* CPU */
    uint8_t r[8];                       /* B C D E H L (unused) A */
    uint8_t f;
    uint16_t sp, pc;
    uint8_t ime, ime_pend, halted, halt_bug, stopped, locked;
    uint8_t ie, iflag;
    uint64_t cycles;                    /* T-cycles since power-on */
    /* memory */
    uint8_t vram[16384], wram[32768], oam[160], hram[128];        /* CGB: two VRAM banks, eight WRAM banks */
    /* Game Boy Color */
    uint8_t cgb_hw, cgb_mode, vbk, svbk, key1, opri, rp, clk_odd, bcps, ocps;
    uint8_t undoc[4], hdma_on, hdma_pend, hdma_len;
    uint16_t hdma_src, hdma_dst;
    uint16_t gdma_left;
    uint8_t bgpal[64], obpal[64];
    uint8_t cram[131072];               /* cartridge RAM (SRAM): 8 KiB on typical cartridges, up to 128 KiB */
    /* timer, serial, joypad */
    uint16_t div;
    uint8_t tima, tma, tac;
    int8_t tima_rel;
    uint8_t sb, sc;
    int32_t ser_cnt;
    uint8_t p1sel, p1_last;
    /* PPU */
    uint8_t lcdc, stat, scy, scx, ly, lyc, bgp, obp0, obp1, wy, wx, dma_reg;
    int32_t dot, m3len;
    uint8_t win_line, in153, stat_line;
    uint64_t frame;
    uint8_t fb[160 * 144];
    /* OAM DMA */
    uint8_t dma_on;
    uint16_t dma_src;
    int32_t dma_pos, dma_delay;
    /* cartridge mapper + RTC */
    uint8_t boot_on, ram_en, ram_bank, mbc_mode, latch_state;
    uint16_t rom_bank;
    uint8_t rtc[5], rtc_latch[5];
    uint32_t rtc_cyc;
    /* APU */
    GbCh ch[4];
    uint8_t nr[0x17], wave[16], apu_on, fs_step;
    int32_t fs_cnt;
    double mix_acc, mix_phase, hp_in, hp_out;
    int32_t mix_n;
} Gb;
static Gb G;
static inline uint64_t cur_frame(void) { return machine == MACH_GBA ? GA.frame : machine == MACH_GB ? G.frame : S.frame; }

/* host controller state */
static uint8_t pad_host[2], pad_mon[2];
static inline uint8_t pad_cur(int i) { return pad_host[i] | pad_mon[i]; }

/* ------------------------------------------------------------------ */
/* Cartridge mappers                                                    */
/*                                                                      */
/* PRG is four 8 KiB slots ($8000-$FFFF), CHR eight 1 KiB slots, the     */
/* nametables a 4-entry map into 4 KiB of RAM. S.mr / S.mw hold the     */
/* registers of whichever mapper is fitted (saved by savevm).           */
/* ------------------------------------------------------------------ */
#define CHR_RAM_BIT 0x80000000u
static size_t chr_ram_size = 8192;
static int hdr_four_screen;
static int mapper_a12, mapper_chr_hook, mapper_cycle, mapper_audio, mapper_mmc5;
static size_t nes_ram_size = 8192;           /* PRG-RAM size (battery file size) */   /* what the core must call for this mapper */

typedef struct { int id; const char *name; const char *boards; } MapperInfo;
static const MapperInfo mapper_list[] = {
    {0, "NROM", "NROM"}, {1, "MMC1", "SxROM"}, {2, "UxROM", "UNROM/UOROM"}, {3, "CNROM", "CNROM"}, {4, "MMC3", "TxROM"}, {5, "MMC5", "ExROM (+audio, ExRAM, scanline IRQ)"},
    {7, "AxROM", "AOROM/ANROM"}, {9, "MMC2", "PNROM (Punch-Out!!)"}, {10, "MMC4", "FxROM"}, {11, "Color Dreams", "Color Dreams"},
    {13, "CPROM", "CPROM (16 KiB CHR RAM)"}, {21, "VRC4 a/c", "Konami VRC4"}, {22, "VRC2 a", "Konami VRC2a"},
    {23, "VRC2 b / VRC4 e,f", "Konami VRC2b/VRC4"}, {24, "VRC6 a", "Konami VRC6 (+audio)"}, {25, "VRC4 b,d / VRC2 c", "Konami VRC4/VRC2c"},
    {26, "VRC6 b", "Konami VRC6 (+audio)"}, {32, "Irem G-101", "G-101"}, {33, "Taito TC0190", "TC0190"},
    {34, "BNROM / NINA-001", "BNROM, NINA-001"}, {38, "Bit Corp. PCI556", "PCI556"}, {66, "GxROM", "GNROM/MHROM"},
    {67, "Sunsoft 3", "Sunsoft-3"}, {69, "Sunsoft FME-7", "FME-7/5A"}, {70, "Bandai 74*161", "Bandai discrete"},
    {71, "Camerica", "BF9093/BF9097"}, {73, "VRC3", "Konami VRC3"}, {75, "VRC1", "Konami VRC1"}, {76, "Namco 3446", "NAMCOT-3446"},
    {79, "NINA-03/06", "AVE NINA-03/06"}, {87, "CHR swap", "Jaleco/Konami 74*139"}, {88, "Namco 3433", "NAMCOT-3433"},
    {93, "Sunsoft 2 (3R)", "Sunsoft-2 on 3R board"}, {94, "UN1ROM", "UN1ROM"}, {95, "Namco 3425", "NAMCOT-3425"},
    {118, "TxSROM", "TKSROM/TLSROM"}, {119, "TQROM", "TQROM"}, {140, "Jaleco JF-11/14", "JF-11/JF-14"},
    {152, "Bandai 74*161 +mirror", "Bandai discrete"}, {154, "Namco 3453", "NAMCOT-3453"}, {180, "UxROM (fixed first)", "Crazy Climber"},
    {184, "Sunsoft 1", "Sunsoft-1"}, {206, "Namco 108", "DxROM/Namco 108"}, {773, "NESPC Desk", "EverDrive N8 Pro core"},
};
static const MapperInfo *mapper_find(int id)
{
    for (size_t i = 0; i < sizeof mapper_list / sizeof *mapper_list; i++)
        if (mapper_list[i].id == id) return &mapper_list[i];
    return NULL;
}

static inline uint32_t n_prg8(void) { return (uint32_t)(prg_size / 0x2000); }
static inline uint32_t n_prg16(void) { return (uint32_t)(prg_size / 0x4000); }

static void set_prg8(int slot, uint32_t b) { S.prg_off[slot] = (uint32_t)(((size_t)b * 0x2000) % prg_size); }
static void set_prg16(int s2, uint32_t b)
{
    uint32_t o = (uint32_t)(((size_t)b * 0x4000) % prg_size);
    S.prg_off[s2 * 2] = o;
    S.prg_off[s2 * 2 + 1] = (uint32_t)((o + 0x2000) % prg_size);
}
static void set_prg32(uint32_t b)
{
    uint32_t o = (uint32_t)(((size_t)b * 0x8000) % prg_size);
    for (int i = 0; i < 4; i++)
        S.prg_off[i] = (uint32_t)((o + i * 0x2000) % prg_size);
}
static void set_chr1(int slot, uint32_t b)
{
    if (chr_is_ram) S.chr_off[slot] = (uint32_t)(((size_t)b * 0x400) % chr_ram_size) | CHR_RAM_BIT;
    else S.chr_off[slot] = (uint32_t)(((size_t)b * 0x400) % chr_size);
}
static void set_chr1_ram(int slot, uint32_t b) { S.chr_off[slot] = (uint32_t)(((size_t)b * 0x400) % 8192) | CHR_RAM_BIT; }
static void set_chr2(int slot, uint32_t b) { set_chr1(slot, b * 2); set_chr1(slot + 1, b * 2 + 1); }
static void set_chr4(int half, uint32_t b)
{
    for (int i = 0; i < 4; i++) set_chr1(half * 4 + i, b * 4 + (uint32_t)i);
}
static void set_chr8(uint32_t b)
{
    for (int i = 0; i < 8; i++)
        set_chr1(i, b * 8 + (uint32_t)i);
}
enum { MIR_A = 0, MIR_B = 1, MIR_V = 2, MIR_H = 3, MIR_4 = 4 };
static void set_mirror(int m)
{
    static const uint8_t t[5][4] = {{0, 0, 0, 0}, {1, 1, 1, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {0, 1, 2, 3}};
    memcpy(S.nt_map, t[m < 0 || m > 4 ? 0 : m], 4);
}
static const char *mirror_name(void)
{
    static const char *names[5] = {"single-screen A", "single-screen B", "vertical", "horizontal", "four-screen"};
    static const uint8_t t[5][4] = {{0, 0, 0, 0}, {1, 1, 1, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {0, 1, 2, 3}};
    for (int i = 0; i < 5; i++)
        if (!memcmp(S.nt_map, t[i], 4)) return names[i];
    return "custom (mapper controlled)";
}
static void mirror_from_reg(int v)               /* 0 vertical, 1 horizontal, 2 single A, 3 single B (VRC / Sunsoft / FME-7) */
{
    static const int m[4] = {MIR_V, MIR_H, MIR_A, MIR_B};
    set_mirror(m[v & 3]);
}

/* ---- MMC1 ---------------------------------------------------------- */
static void mmc1_update(void)
{
    uint8_t c = S.mmc[0];
    set_mirror(c & 3);
    int pm = (c >> 2) & 3;
    uint32_t pb = S.mmc[3] & 0x0F, nb16 = n_prg16();
    if (pm < 2) set_prg32(pb >> 1);
    else if (pm == 2) { set_prg16(0, 0); set_prg16(1, pb); }
    else { set_prg16(0, pb); set_prg16(1, nb16 - 1); }
    if (c & 0x10) {
        for (int i = 0; i < 4; i++) set_chr1(i, S.mmc[1] * 4 + (uint32_t)i);
        for (int i = 0; i < 4; i++) set_chr1(4 + i, S.mmc[2] * 4 + (uint32_t)i);
    } else {
        uint32_t b = S.mmc[1] & 0x1E;
        for (int i = 0; i < 8; i++) set_chr1(i, b * 4 + (uint32_t)i);
    }
}

/* ---- MMC3 family: 4 (MMC3), 118, 119, and the simpler Namco 108 family 206/88/95/154/76 ----
   mr[0] bank select, mr[1..8] R0..R7, mr[9] IRQ latch, mr[10] counter, mr[11] reload flag, mr[12] IRQ enable */
static int mmc3_full(void) { return mapper_id == 4 || mapper_id == 118 || mapper_id == 119; }

static void mmc3_chr_bank(int slot, uint32_t b)
{
    if (mapper_id == 119) { if (b & 0x40) set_chr1_ram(slot, b & 7); else set_chr1(slot, b & 0x3F); }
    else set_chr1(slot, b);
}

static void mmc3_update(void)
{
    uint8_t *R = &S.mr[1];
    int full = mmc3_full(), inv = full && (S.mr[0] & 0x80), mode = full && (S.mr[0] & 0x40);
    uint32_t n = n_prg8(), cb[8];
    if (mapper_id == 76) {                                    /* four 2 KiB banks from R2..R5 */
        for (int i = 0; i < 4; i++) { cb[i * 2] = (uint32_t)R[2 + i] * 2; cb[i * 2 + 1] = (uint32_t)R[2 + i] * 2 + 1; }
    } else {
        uint32_t a0 = R[0] & ~1u, a1 = R[1] & ~1u;
        if (mapper_id == 88) { a0 &= 0x3F; a1 &= 0x3F; }
        uint32_t x[8] = {a0, a0 + 1, a1, a1 + 1, R[2], R[3], R[4], R[5]};
        if (mapper_id == 88) for (int i = 4; i < 8; i++) x[i] = (x[i] & 0x3F) | 0x40;
        for (int i = 0; i < 8; i++) cb[i] = x[inv ? (i + 4) & 7 : i];
    }
    for (int i = 0; i < 8; i++) mmc3_chr_bank(i, cb[i]);
    set_prg8(mode ? 2 : 0, R[6]);
    set_prg8(1, R[7]);
    set_prg8(mode ? 0 : 2, n - 2);
    set_prg8(3, n - 1);
    if (mapper_id == 118) {                                   /* CHR bit 7 of the bank at $0000-$0FFF picks the nametable */
        for (int i = 0; i < 4; i++) S.nt_map[i] = (cb[i] >> 7) & 1;
    } else if (mapper_id == 95) {
        uint8_t a = (R[0] >> 5) & 1, b = (R[1] >> 5) & 1;
        S.nt_map[0] = S.nt_map[1] = a; S.nt_map[2] = S.nt_map[3] = b;
    }
}

static void mmc3_clock(void)
{
    if (S.mr[11] || S.mr[10] == 0) { S.mr[10] = S.mr[9]; S.mr[11] = 0; }
    else S.mr[10]--;
    if (S.mr[10] == 0 && S.mr[12]) S.mirq = 1;
}

static void mmc3_write(uint16_t a, uint8_t v)
{
    int full = mmc3_full();
    switch (a & (full ? 0xE001 : 0x8001)) {
    case 0x8000: S.mr[0] = v; mmc3_update(); break;
    case 0x8001: S.mr[1 + (S.mr[0] & 7)] = v; mmc3_update(); break;
    case 0xA000: if (mapper_id != 118 && !hdr_four_screen) set_mirror((v & 1) ? MIR_H : MIR_V); break;
    case 0xC000: S.mr[9] = v; break;
    case 0xC001: S.mr[10] = 0; S.mr[11] = 1; break;
    case 0xE000: S.mr[12] = 0; S.mirq = 0; break;
    case 0xE001: S.mr[12] = 1; break;
    default: break;
    }
    if (mapper_id == 154) set_mirror((v >> 6) & 1);           /* Namco 3453: bit 6 selects the single screen */
}

/* ---- MMC2 / MMC4: CHR banks switch when the PPU fetches tile $FD/$FE ---- */
static void mmc2_chr(void)
{
    set_chr4(0, S.mr[S.mr[5] ? 2 : 1] & 0x1F);
    set_chr4(1, S.mr[S.mr[6] ? 4 : 3] & 0x1F);
}
static void mapper_chr_fetch(uint16_t a)                    /* called for every pattern fetch when mapper_chr_hook */
{
    uint16_t b = a & 0x1FF8;
    int side, val;
    if (b == 0x0FD8) { side = 5; val = 0; }
    else if (b == 0x0FE8) { side = 5; val = 1; }
    else if (b == 0x1FD8) { side = 6; val = 0; }
    else if (b == 0x1FE8) { side = 6; val = 1; }
    else return;
    if (S.mr[side] != val) { S.mr[side] = (uint8_t)val; mmc2_chr(); }
}

/* ---- Konami VRC2/VRC4 (21 22 23 25): mr[0..1] PRG, mr[2..9] CHR low, mr[10..17] CHR high, mr[18] swap,
        mr[19] IRQ latch, mr[20] IRQ counter, mr[21] IRQ control (A=1 E=2 M=4); mw[0] prescaler ---- */
static int vrc_reg(uint16_t a)
{
    switch (mapper_id) {
    case 21: return ((a >> 1) & 1) | (((a >> 2) & 1) << 1) | ((a >> 6) & 1) | (((a >> 7) & 1) << 1);
    case 22: return ((a >> 1) & 1) | ((a & 1) << 1);
    case 23: return (a & 1) | (((a >> 1) & 1) << 1) | ((a >> 2) & 1) | (((a >> 3) & 1) << 1);
    default: return ((a >> 1) & 1) | ((a & 1) << 1) | ((a >> 3) & 1) | (((a >> 2) & 1) << 1);
    }
}
static void vrc24_update(void)
{
    uint32_t n = n_prg8();
    if (S.mr[18]) { set_prg8(0, n - 2); set_prg8(2, S.mr[0]); } else { set_prg8(0, S.mr[0]); set_prg8(2, n - 2); }
    set_prg8(1, S.mr[1]);
    set_prg8(3, n - 1);
    for (int i = 0; i < 8; i++) {
        uint32_t b = (uint32_t)(S.mr[2 + i] & 0xF) | ((uint32_t)(S.mr[10 + i] & 0x1F) << 4);
        if (mapper_id == 22) b >>= 1;                         /* VRC2a: the lowest CHR line is not connected */
        set_chr1(i, b);
    }
}

/* shared VRC IRQ counter (VRC4 and VRC6): latch/counter/control/prescaler */
static void vrc_irq_clock(void)
{
    if (S.mr[20] == 0xFF) { S.mr[20] = S.mr[19]; S.mirq = 1; }
    else S.mr[20]++;
}
static void vrc_irq_tick(void)
{
    if (!(S.mr[21] & 2)) return;
    if (S.mr[21] & 4) vrc_irq_clock();                        /* cycle mode */
    else {                                                    /* scanline mode: one clock per 341 PPU dots */
        S.mw[0] = (uint16_t)(S.mw[0] + 3);
        if (S.mw[0] >= 341) { S.mw[0] = (uint16_t)(S.mw[0] - 341); vrc_irq_clock(); }
    }
}
static void vrc_irq_write(int r, uint8_t v)
{
    switch (r) {
    case 0: S.mr[19] = (uint8_t)((S.mr[19] & 0xF0) | (v & 0xF)); break;      /* VRC4: latch nibbles; VRC6: whole byte (below) */
    case 1: S.mr[19] = (uint8_t)((S.mr[19] & 0x0F) | ((v & 0xF) << 4)); break;
    case 2:
        S.mr[21] = (uint8_t)(v & 7); S.mirq = 0;
        if (v & 2) { S.mr[20] = S.mr[19]; S.mw[0] = 0; }
        break;
    default:
        S.mirq = 0;
        S.mr[21] = (uint8_t)((S.mr[21] & ~2) | ((S.mr[21] & 1) << 1));
        break;
    }
}

static void vrc24_write(uint16_t a, uint8_t v)
{
    int r = vrc_reg(a);
    switch (a & 0xF000) {
    case 0x8000: S.mr[0] = v & 0x1F; vrc24_update(); break;
    case 0xA000: S.mr[1] = v & 0x1F; vrc24_update(); break;
    case 0x9000:
        if (r < 2) { if (!hdr_four_screen) mirror_from_reg(v & 3); }
        else { S.mr[18] = (v >> 1) & 1; vrc24_update(); }
        break;
    case 0xB000: case 0xC000: case 0xD000: case 0xE000: {
        int idx = (((a >> 12) - 0xB) << 1) | (r >> 1);
        if (r & 1) S.mr[10 + idx] = v & 0x1F; else S.mr[2 + idx] = v & 0xF;
        vrc24_update();
        break;
    }
    case 0xF000: vrc_irq_write(r, v); break;
    default: break;
    }
}

/* ---- Konami VRC6 (24, 26) with its three extra sound channels ---- */
static int vrc6_reg(uint16_t a) { return mapper_id == 26 ? (((a & 1) << 1) | ((a >> 1) & 1)) : (a & 3); }

static void vrc6_write(uint16_t a, uint8_t v)
{
    int r = vrc6_reg(a);
    Vrc6 *V = &S.vrc6;
    switch (a & 0xF000) {
    case 0x8000: set_prg16(0, v & 0xF); break;
    case 0xC000: set_prg8(2, v & 0x1F); break;
    case 0x9000: case 0xA000: {
        int c = (a & 0xF000) == 0x9000 ? 0 : 1;
        if (r == 0) { V->vol[c] = v & 0xF; V->duty[c] = (v >> 4) & 7; V->mode[c] = v >> 7; }
        else if (r == 1) V->period[c] = (uint16_t)((V->period[c] & 0xF00) | v);
        else if (r == 2) { V->period[c] = (uint16_t)((V->period[c] & 0xFF) | ((v & 0xF) << 8)); V->en[c] = v >> 7; if (!V->en[c]) V->step[c] = 0; }
        else if (c == 0) V->ctl = v & 7;                              /* $9003: halt / frequency scaling */
        break;
    }
    case 0xB000:
        if (r == 0) V->rate = v & 0x3F;
        else if (r == 1) V->period[2] = (uint16_t)((V->period[2] & 0xF00) | v);
        else if (r == 2) { V->period[2] = (uint16_t)((V->period[2] & 0xFF) | ((v & 0xF) << 8)); V->en[2] = v >> 7; if (!V->en[2]) V->acc = 0; }
        else mirror_from_reg((v >> 2) & 3);                          /* $B003: mirroring (CHR modes other than 0 are not emulated) */
        break;
    case 0xD000: case 0xE000: {
        int slot = (((a >> 12) - 0xD) << 2) | r;
        set_chr1(slot, v);
        break;
    }
    case 0xF000:
        if (r == 0) S.mr[19] = v;
        else vrc_irq_write(r == 1 ? 2 : 3, v);
        break;
    default: break;
    }
}

static void vrc6_tick(void)
{
    Vrc6 *V = &S.vrc6;
    if (V->ctl & 1) return;                                          /* halt */
    int sh = (V->ctl & 4) ? 8 : (V->ctl & 2) ? 4 : 0;
    for (int c = 0; c < 2; c++) {
        if (!V->en[c]) continue;
        if (--V->timer[c] <= 0) { V->timer[c] = (V->period[c] >> sh) + 1; V->step[c] = (V->step[c] + 1) & 15; }
    }
    if (V->en[2] && --V->timer[2] <= 0) {
        V->timer[2] = (V->period[2] >> sh) + 1;
        if (!(V->sstep & 1)) V->acc = (uint8_t)(V->acc + V->rate);
        if (++V->sstep >= 14) { V->sstep = 0; V->acc = 0; }
    }
}
static double vrc6_out(void)
{
    Vrc6 *V = &S.vrc6;
    int s = 0;
    for (int c = 0; c < 2; c++)
        if (V->en[c] && (V->mode[c] || V->step[c] <= V->duty[c])) s += V->vol[c];
    if (V->en[2]) s += V->acc >> 3;
    return s * 0.0085;
}

/* ---- other ASIC mappers ---------------------------------------------- */
static void g101_update(void)                                          /* 32: mr[0] R0, mr[1] R1, mr[2] control */
{
    uint32_t n = n_prg8();
    if (S.mr[2] & 2) { set_prg8(0, n - 2); set_prg8(2, S.mr[0]); } else { set_prg8(0, S.mr[0]); set_prg8(2, n - 2); }
    set_prg8(1, S.mr[1]);
    set_prg8(3, n - 1);
}

static void vrc1_update(void)                                          /* 75: mr[0..1] CHR low, mr[2] high bits */
{
    set_chr4(0, (uint32_t)(S.mr[0] & 0xF) | (uint32_t)(((S.mr[2] >> 1) & 1) << 4));
    set_chr4(1, (uint32_t)(S.mr[1] & 0xF) | (uint32_t)(((S.mr[2] >> 2) & 1) << 4));
}

static void fme7_write(uint8_t v)                                      /* 69 parameter write; mr[0] = command */
{
    int cmd = S.mr[0] & 0xF;
    if (cmd < 8) set_chr1(cmd, v);
    else switch (cmd) {
    case 8: break;                                                     /* $6000 area: always RAM here */
    case 9: set_prg8(0, v & 0x3F); break;
    case 10: set_prg8(1, v & 0x3F); break;
    case 11: set_prg8(2, v & 0x3F); break;
    case 12: mirror_from_reg(v & 3); break;
    case 13: S.mr[10] = v; S.mirq = 0; break;
    case 14: S.mw[0] = (uint16_t)((S.mw[0] & 0xFF00) | v); break;
    default: S.mw[0] = (uint16_t)((S.mw[0] & 0x00FF) | (v << 8)); break;
    }
}


/* ---- MMC5 ---------------------------------------------------------- */
/* PRG: four modes, ROM or RAM per bank. CHR: two register sets (A for sprites, B for the background in 8x16 mode).
   Nametables: $5105 picks CIRAM 0/1, ExRAM (S.nt page 2) or the fill page (S.nt page 3) for each of the four screens.
   ExRAM modes: 0/1 nametable (1 = extended attributes: palette + 4 KiB CHR bank per tile), 2 RAM, 3 read-only RAM.
   The scanline IRQ counts rendered lines (the real chip spots three identical nametable fetches). */
static const uint8_t mm5_len[32] = {10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
                                    12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30};
static const uint8_t mm5_duty[4][8] = {{0, 1, 0, 0, 0, 0, 0, 0}, {0, 1, 1, 0, 0, 0, 0, 0},
                                       {0, 1, 1, 1, 1, 0, 0, 0}, {1, 0, 0, 1, 1, 1, 1, 1}};

static inline int mm5_ram_banks(void) { return (int)(nes_ram_size / 8192); }
static inline int mm5_ram_wr_ok(void) { return S.mm5.ram_p1 == 2 && S.mm5.ram_p2 == 1; }

static uint32_t mm5_chr_off(uint32_t b1k)
{
    if (chr_is_ram) return (uint32_t)(((size_t)b1k * 0x400) % chr_ram_size) | CHR_RAM_BIT;
    return (uint32_t)(((size_t)b1k * 0x400) % chr_size);
}

static void mmc5_chr_load(int set)                       /* copy a register set into the live CHR slots */
{
    Mmc5 *M = &S.mm5;
    memcpy(S.chr_off, set ? M->chr_b : M->chr_a, sizeof S.chr_off);
    M->chr_sel = (uint8_t)set;
}

static void mmc5_chr_rebuild(void)
{
    Mmc5 *M = &S.mm5;
    unsigned hi = (unsigned)(M->chr_hi & 3) << 8;
#define MM5R(i) ((unsigned)M->chr_lo[i] | hi)
    for (int s = 0; s < 8; s++) {
        unsigned a, b;
        switch (M->chr_mode & 3) {
        case 0: a = MM5R(7) * 8 + (unsigned)s; b = MM5R(11) * 8 + (unsigned)s; break;
        case 1: a = MM5R(s < 4 ? 3 : 7) * 4 + (unsigned)(s & 3); b = MM5R(11) * 4 + (unsigned)(s & 3); break;
        case 2: a = MM5R(1 + (s >> 1) * 2) * 2 + (unsigned)(s & 1); b = MM5R((s & 2) ? 11 : 9) * 2 + (unsigned)(s & 1); break;
        default: a = MM5R(s); b = MM5R(8 + (s & 3)); break;
        }
        M->chr_a[s] = mm5_chr_off(a);
        M->chr_b[s] = mm5_chr_off(b);
    }
#undef MM5R
    mmc5_chr_load(M->chr_last);
}

static inline void mmc5_chr_select(int bg)               /* before a background (1) or sprite (0) pattern fetch */
{
    Mmc5 *M = &S.mm5;
    int set = (S.ctrl & 0x20) ? bg : M->chr_last;        /* 8x8 sprites: the most recently written set serves everything */
    if (set != M->chr_sel) mmc5_chr_load(set);
}

static void mmc5_prg_rebuild(void)
{
    Mmc5 *M = &S.mm5;
    int rb = mm5_ram_banks();
    uint32_t n8 = n_prg8();
    M->prg_ramoff[4] = (uint32_t)(((M->prg_reg[0] & 7) % rb) * 8192);
    for (int i = 0; i < 4; i++) M->prg_isram[i] = 0;
    for (int slot = 0; slot < 4; slot++) {
        uint8_t reg = 0; unsigned sub = 0;
        switch (M->prg_mode & 3) {
        case 0: reg = (uint8_t)(M->prg_reg[4] | 0x80); sub = (unsigned)slot; break;                       /* 32 KiB, always ROM */
        case 1: if (slot < 2) { reg = M->prg_reg[2]; sub = (unsigned)slot; } else { reg = (uint8_t)(M->prg_reg[4] | 0x80); sub = (unsigned)(slot - 2); } break;
        case 2: if (slot < 2) { reg = M->prg_reg[2]; sub = (unsigned)slot; } else if (slot == 2) reg = M->prg_reg[3]; else reg = (uint8_t)(M->prg_reg[4] | 0x80); break;
        default: reg = (slot == 3) ? (uint8_t)(M->prg_reg[4] | 0x80) : M->prg_reg[1 + slot]; break;
        }
        unsigned mask = (M->prg_mode & 3) == 0 ? 0x7C : ((M->prg_mode & 3) == 1 || (slot < 2 && (M->prg_mode & 3) == 2)) ? 0x7E : 0x7F;
        unsigned bank = ((unsigned)reg & mask) + sub;
        if (reg & 0x80) S.prg_off[slot] = (uint32_t)(((size_t)bank % n8) * 0x2000);
        else { M->prg_isram[slot] = 1; M->prg_ramoff[slot] = (uint32_t)((((bank & 7)) % (unsigned)rb) * 8192); }
    }
}

static void mmc5_fill_update(void)
{
    Mmc5 *M = &S.mm5;
    memset(S.nt + 3072, M->fill_tile, 960);
    memset(S.nt + 3072 + 960, (M->fill_color & 3) * 0x55, 64);
}

static void mmc5_irq_update(void) { S.mirq = (uint8_t)(S.mm5.irq_pend && S.mm5.irq_en); }

static void mmc5_power(void)
{
    Mmc5 *M = &S.mm5;
    memset(M, 0, sizeof *M);
    M->prg_mode = 3; M->chr_mode = 3; M->exram_mode = 0;
    for (int i = 0; i < 5; i++) M->prg_reg[i] = 0xFF;
    M->prg_reg[0] = 0;
    M->chr_sel = 2; M->pl_timer[0] = M->pl_timer[1] = 0;
    memset(S.nt, 0, sizeof S.nt);
    mmc5_prg_rebuild();
    mmc5_chr_rebuild();
    mmc5_fill_update();
    for (int i = 0; i < 4; i++) S.nt_map[i] = 0;
    S.mirq = 0;
}

static uint8_t mmc5_rd(uint16_t a, uint8_t bus, int side)
{
    Mmc5 *M = &S.mm5;
    if (a >= 0x8000) {
        int s = (a >> 13) & 3;
        uint8_t v = M->prg_isram[s] ? S.prg_ram[M->prg_ramoff[s] + (a & 0x1FFF)] : rom_prg[S.prg_off[s] + (a & 0x1FFF)];
        if (side && a < 0xC000 && (M->pcm_ctl & 1) && v) M->pcm = v;     /* PCM read mode samples what the CPU reads from $8000-$BFFF */
        return v;
    }
    if (a >= 0x6000) return S.prg_ram[M->prg_ramoff[4] + (a & 0x1FFF)];
    if (a >= 0x5C00) return M->exram_mode >= 2 ? S.nt[2048 + (a & 0x3FF)] : bus;
    switch (a) {
    case 0x5204: {
        uint8_t v = (uint8_t)((M->irq_pend << 7) | (M->in_frame << 6));
        if (side) { M->irq_pend = 0; mmc5_irq_update(); }
        return v;
    }
    case 0x5205: return (uint8_t)(M->mul_a * M->mul_b);
    case 0x5206: return (uint8_t)((M->mul_a * M->mul_b) >> 8);
    case 0x5010: return 0;
    case 0x5015: return (uint8_t)((M->pl_len[0] ? 1 : 0) | (M->pl_len[1] ? 2 : 0));
    default: return bus;
    }
}

static void mmc5_wr(uint16_t a, uint8_t v)
{
    Mmc5 *M = &S.mm5;
    if (a >= 0x8000) {
        int s = (a >> 13) & 3;
        if (M->prg_isram[s] && mm5_ram_wr_ok()) S.prg_ram[M->prg_ramoff[s] + (a & 0x1FFF)] = v;
        return;
    }
    if (a >= 0x6000) { if (mm5_ram_wr_ok()) S.prg_ram[M->prg_ramoff[4] + (a & 0x1FFF)] = v; return; }
    if (a >= 0x5C00) {
        if (M->exram_mode <= 1) S.nt[2048 + (a & 0x3FF)] = M->in_frame ? v : 0;
        else if (M->exram_mode == 2) S.nt[2048 + (a & 0x3FF)] = v;
        return;
    }
    if (a >= 0x5000 && a <= 0x5007) {                                  /* the two pulse channels */
        int c = (a >= 0x5004), r = a & 3;
        switch (r) {
        case 0: M->pl_duty[c] = v >> 6; M->pl_halt[c] = (v >> 5) & 1; M->pl_cv[c] = (v >> 4) & 1; M->pl_vol[c] = v & 15; break;
        case 2: M->pl_reload[c] = (uint16_t)((M->pl_reload[c] & 0x700) | v); break;
        case 3:
            M->pl_reload[c] = (uint16_t)((M->pl_reload[c] & 0xFF) | ((v & 7) << 8));
            if (M->pl_en[c]) M->pl_len[c] = mm5_len[v >> 3];
            M->pl_seq[c] = 0; M->pl_es[c] = 1;
            break;
        default: break;
        }
        return;
    }
    switch (a) {
    case 0x5010: M->pcm_ctl = v; break;
    case 0x5011: if (!(M->pcm_ctl & 1) && v) M->pcm = v; break;
    case 0x5015:
        for (int c = 0; c < 2; c++) { M->pl_en[c] = (v >> c) & 1; if (!M->pl_en[c]) M->pl_len[c] = 0; }
        break;
    case 0x5100: M->prg_mode = v & 3; mmc5_prg_rebuild(); break;
    case 0x5101: M->chr_mode = v & 3; mmc5_chr_rebuild(); break;
    case 0x5102: M->ram_p1 = v & 3; break;
    case 0x5103: M->ram_p2 = v & 3; break;
    case 0x5104: M->exram_mode = v & 3; break;
    case 0x5105: M->nt_reg = v; for (int i = 0; i < 4; i++) S.nt_map[i] = (v >> (2 * i)) & 3; break;
    case 0x5106: M->fill_tile = v; mmc5_fill_update(); break;
    case 0x5107: M->fill_color = v & 3; mmc5_fill_update(); break;
    case 0x5113: case 0x5114: case 0x5115: case 0x5116: case 0x5117:
        M->prg_reg[a - 0x5113] = v; mmc5_prg_rebuild(); break;
    case 0x5130: M->chr_hi = v & 3; mmc5_chr_rebuild(); break;
    case 0x5200: M->split_ctl = v; break;
    case 0x5201: M->split_scroll = v; break;
    case 0x5202: M->split_bank = v; break;
    case 0x5203: M->irq_cmp = v; break;
    case 0x5204: M->irq_en = v >> 7; mmc5_irq_update(); break;
    case 0x5205: M->mul_a = v; break;
    case 0x5206: M->mul_b = v; break;
    default:
        if (a >= 0x5120 && a <= 0x512B) { M->chr_lo[a - 0x5120] = v; M->chr_last = (uint8_t)(a >= 0x5128); mmc5_chr_rebuild(); }
        break;
    }
}

/* PPU side: called once per rendered scanline at dot 3 (where the chip sees the repeated nametable fetch) */
static void mmc5_ppu_line(int sc, int dt, int rendering)
{
    Mmc5 *M = &S.mm5;
    if (dt == 3 && sc < 240 && rendering) {
        if (!M->in_frame) { M->in_frame = 1; M->scan_cnt = 0; }
        else if (++M->scan_cnt == M->irq_cmp) { M->irq_pend = 1; mmc5_irq_update(); }
    } else if (sc == 241 && dt == 1) {
        M->in_frame = 0; M->scan_cnt = 0;
        if (M->chr_sel != M->chr_last) mmc5_chr_load(M->chr_last);
    }
}

static inline uint8_t mm5_chr4k_rd(unsigned bank4k, unsigned off)      /* byte from a 4 KiB bank (split screen / extended attributes) */
{
    size_t o = ((size_t)bank4k * 4096 + off);
    if (chr_is_ram) return S.chr_ram[o % chr_ram_size];
    return rom_chr[o % chr_size];
}

/* Background tile override for the split screen and extended-attribute mode; returns 1 when it produced the tile. */
static int mmc5_bg_tile(int col, int scan, int ty_nt, uint16_t na, int cy, int fy, uint8_t *lo, uint8_t *hi, uint8_t *pal)
{
    Mmc5 *M = &S.mm5;
    (void)ty_nt;
    if ((M->split_ctl & 0x80) && M->in_frame) {
        int n = M->split_ctl & 31, right = (M->split_ctl >> 6) & 1;
        if (right ? col >= n : col < n) {
            unsigned ys = (unsigned)(scan + M->split_scroll) % 240, ty = ys >> 3, c = (unsigned)(col & 31);
            uint8_t tile = S.nt[2048 + ty * 32 + c];
            uint8_t at = S.nt[2048 + 0x3C0 + ((ty >> 2) << 3) + (c >> 2)];
            int sh = (int)(((ty & 2) << 1) | (c & 2));
            *pal = (at >> sh) & 3;
            unsigned off = (unsigned)tile * 16 + (ys & 7);
            *lo = mm5_chr4k_rd(M->split_bank, off); *hi = mm5_chr4k_rd(M->split_bank, off + 8);
            return 1;
        }
    }
    if (M->exram_mode == 1) {
        uint8_t ex = S.nt[2048 + (na & 0x3FF)];
        uint8_t tile = S.nt[((unsigned)S.nt_map[(na >> 10) & 3] << 10) | (na & 0x3FF)];
        unsigned bank = ((unsigned)(M->chr_hi & 3) << 6) | (ex & 0x3F);
        (void)cy;
        *pal = ex >> 6;
        *lo = mm5_chr4k_rd(bank, (unsigned)tile * 16 + (unsigned)fy);
        *hi = mm5_chr4k_rd(bank, (unsigned)tile * 16 + (unsigned)fy + 8);
        return 1;
    }
    return 0;
}

static void mmc5_tick(void)                                              /* every CPU cycle: pulse timers and the 240 Hz frame clock */
{
    Mmc5 *M = &S.mm5;
    M->fc += 2;
    if (M->fc >= 14915) {                                                /* 7457.5 CPU cycles */
        M->fc -= 14915;
        for (int c = 0; c < 2; c++) {
            if (M->pl_es[c]) { M->pl_es[c] = 0; M->pl_edec[c] = 15; M->pl_ed[c] = M->pl_vol[c]; }
            else if (M->pl_ed[c] == 0) { M->pl_ed[c] = M->pl_vol[c]; if (M->pl_edec[c] > 0) M->pl_edec[c]--; else if (M->pl_halt[c]) M->pl_edec[c] = 15; }
            else M->pl_ed[c]--;
            if (!M->pl_halt[c] && M->pl_len[c]) M->pl_len[c]--;
        }
    }
    if ((M->odd ^= 1)) {
        for (int c = 0; c < 2; c++) {
            if (M->pl_timer[c] == 0) { M->pl_timer[c] = M->pl_reload[c]; M->pl_seq[c] = (M->pl_seq[c] + 1) & 7; }
            else M->pl_timer[c]--;
        }
    }
}

static double mmc5_audio_out(void)
{
    Mmc5 *M = &S.mm5;
    int n = 0;
    for (int c = 0; c < 2; c++)
        if (M->pl_len[c] && mm5_duty[M->pl_duty[c]][M->pl_seq[c]]) n += M->pl_cv[c] ? M->pl_vol[c] : M->pl_edec[c];
    return (n ? 95.52 / (8128.0 / n + 100.0) : 0.0) + M->pcm * 0.002;
}

/* ---- called by the core ------------------------------------------------ */
static void mapper_cpu_tick(void)                                      /* every CPU cycle, when mapper_cycle */
{
    switch (mapper_id) {
    case 5: mmc5_tick(); break;
    case 21: case 22: case 23: case 25: vrc_irq_tick(); break;
    case 24: case 26: vrc_irq_tick(); vrc6_tick(); break;
    case 67:
        if (S.mr[1] && S.mw[0]-- == 0) { S.mirq = 1; S.mr[1] = 0; }
        break;
    case 69:
        if (S.mr[10] & 0x80) {
            if (S.mw[0]-- == 0 && (S.mr[10] & 1)) S.mirq = 1;
        }
        break;
    case 73:
        if (S.mr[0] & 2) {
            if (S.mr[0] & 4) {
                if ((S.mw[1] & 0xFF) == 0xFF) { S.mw[1] = (uint16_t)((S.mw[1] & 0xFF00) | (S.mw[0] & 0xFF)); S.mirq = 1; }
                else S.mw[1]++;
            } else if (S.mw[1] == 0xFFFF) { S.mw[1] = S.mw[0]; S.mirq = 1; }
            else S.mw[1]++;
        }
        break;
    default: break;
    }
}
static double mapper_audio_out(void) { return mapper_mmc5 ? mmc5_audio_out() : vrc6_out(); }
static void mapper_a12_clock(void) { mmc3_clock(); }

static void mapper_power(void)
{
    uint32_t n8 = n_prg8(), n16 = n_prg16();
    memset(S.mr, 0, sizeof S.mr);
    memset(S.mw, 0, sizeof S.mw);
    memset(&S.vrc6, 0, sizeof S.vrc6);
    S.mirq = 0;
    set_mirror(hdr_four_screen ? MIR_4 : hdr_mirror);
    set_prg32(0);
    set_chr8(0);
    switch (mapper_id) {
    case 5: mmc5_power(); break;
    case 1: S.mmc[0] = 0x0C; S.mmc[1] = S.mmc[2] = S.mmc[3] = 0; S.mmc_sh = S.mmc_cnt = 0; mmc1_update(); break;
    case 2: case 70: case 71: case 93: case 94: case 152:
        set_prg16(0, 0); set_prg16(1, n16 - 1); break;
    case 180: set_prg16(0, 0); set_prg16(1, 0); break;
    case 7: set_mirror(MIR_A); break;
    case 4: case 118: case 119: case 206: case 88: case 95: case 154: case 76: {
        static const uint8_t def[8] = {0, 2, 4, 5, 6, 7, 0, 1};
        for (int i = 0; i < 8; i++) S.mr[1 + i] = def[i];
        mmc3_update();
        if (mapper_id == 154) set_mirror(MIR_A);
        break;
    }
    case 9: case 10:
        if (mapper_id == 9) { set_prg8(0, 0); set_prg8(1, n8 - 3); set_prg8(2, n8 - 2); set_prg8(3, n8 - 1); }
        else { set_prg16(0, 0); set_prg16(1, n16 - 1); }
        S.mr[5] = S.mr[6] = 1;
        mmc2_chr();
        break;
    case 13: set_chr4(0, 0); set_chr4(1, 0); break;
    case 21: case 22: case 23: case 25: vrc24_update(); break;
    case 24: case 26: set_prg16(0, 0); set_prg8(2, 0); set_prg8(3, n8 - 1); break;
    case 32: g101_update(); break;
    case 33: set_prg8(0, 0); set_prg8(1, 1); set_prg8(2, n8 - 2); set_prg8(3, n8 - 1); break;
    case 67: set_prg16(0, 0); set_prg16(1, n16 - 1); break;
    case 69: set_prg8(3, n8 - 1); break;
    case 73: set_prg16(0, 0); set_prg16(1, n16 - 1); break;
    case 75: set_prg8(0, 0); set_prg8(1, 0); set_prg8(2, 0); set_prg8(3, n8 - 1); S.mr[1] = 1; vrc1_update(); break;
    default: break;
    }
}

/* $4020-$7FFF writes (boards with registers in the low area) */
static void map_wr_low(uint16_t a, uint8_t v)
{
    switch (mapper_id) {
    case 34: if (chr_size) {                                           /* NINA-001 */
            if (a == 0x7FFD) set_prg32(v & 1);
            else if (a == 0x7FFE) set_chr4(0, v & 0xF);
            else if (a == 0x7FFF) set_chr4(1, v & 0xF);
        } break;
    case 38: if (a >= 0x7000) { set_prg32(v & 3); set_chr8((v >> 2) & 3); } break;
    case 79: if ((a & 0xE100) == 0x4100) { set_prg32((v >> 3) & 1); set_chr8(v & 7); } break;
    case 87: if (a >= 0x6000) set_chr8(((v & 1) << 1) | ((v >> 1) & 1)); break;
    case 140: if (a >= 0x6000) { set_prg32((v >> 4) & 3); set_chr8(v & 0xF); } break;
    case 184: if (a >= 0x6000) { set_chr4(0, v & 7); set_chr4(1, 4 | ((v >> 4) & 3)); } break;
    default: break;
    }
}

static void map_wr(uint16_t a, uint8_t v)
{
    switch (mapper_id) {
    case 1:
        if (v & 0x80) { S.mmc_sh = 0; S.mmc_cnt = 0; S.mmc[0] |= 0x0C; mmc1_update(); return; }
        S.mmc_sh |= (uint8_t)((v & 1) << S.mmc_cnt);
        if (++S.mmc_cnt == 5) {
            S.mmc[(a >> 13) & 3] = S.mmc_sh;
            S.mmc_sh = 0; S.mmc_cnt = 0;
            mmc1_update();
        }
        break;
    case 2: set_prg16(0, v & 0x0F); break;
    case 3: set_chr8(v & 3); break;
    case 7: set_prg32(v & 7); set_mirror((v >> 4) & 1); break;
    case 4: case 118: case 119: mmc3_write(a, v); break;
    case 206: case 88: case 95: case 154: case 76:
        if (a < 0xA000) mmc3_write(a, v);
        else if (mapper_id == 154) set_mirror((v >> 6) & 1);          /* Namco 3453 reacts to every write */
        break;
    case 9: case 10:
        switch (a & 0xF000) {
        case 0xA000: if (mapper_id == 9) set_prg8(0, v & 0xF); else set_prg16(0, v & 0xF); break;
        case 0xB000: S.mr[1] = v; mmc2_chr(); break;
        case 0xC000: S.mr[2] = v; mmc2_chr(); break;
        case 0xD000: S.mr[3] = v; mmc2_chr(); break;
        case 0xE000: S.mr[4] = v; mmc2_chr(); break;
        case 0xF000: set_mirror((v & 1) ? MIR_H : MIR_V); break;
        default: break;
        }
        break;
    case 11: set_prg32(v & 0xF); set_chr8(v >> 4); break;
    case 13: set_chr4(1, v & 3); break;
    case 21: case 22: case 23: case 25: vrc24_write(a, v); break;
    case 24: case 26: vrc6_write(a, v); break;
    case 32:
        switch (a & 0xF000) {
        case 0x8000: S.mr[0] = v & 0x1F; g101_update(); break;
        case 0x9000: S.mr[2] = v; set_mirror((v & 1) ? MIR_H : MIR_V); g101_update(); break;
        case 0xA000: S.mr[1] = v & 0x1F; g101_update(); break;
        case 0xB000: set_chr1(a & 7, v); break;
        default: break;
        }
        break;
    case 33:
        switch (a & 0xA003) {
        case 0x8000: set_prg8(0, v & 0x3F); set_mirror((v & 0x40) ? MIR_H : MIR_V); break;
        case 0x8001: set_prg8(1, v & 0x3F); break;
        case 0x8002: set_chr2(0, v); break;
        case 0x8003: set_chr2(2, v); break;
        case 0xA000: case 0xA001: case 0xA002: case 0xA003: set_chr1(4 + (a & 3), v); break;
        default: break;
        }
        break;
    case 34: if (!chr_size) set_prg32(v); break;                        /* BNROM */
    case 66: set_prg32((v >> 4) & 3); set_chr8(v & 3); break;
    case 67:
        switch (a & 0xF800) {
        case 0x8800: set_chr2(0, v); break;
        case 0x9800: set_chr2(2, v); break;
        case 0xA800: set_chr2(4, v); break;
        case 0xB800: set_chr2(6, v); break;
        case 0xC800:
            if (!S.mr[0]) S.mw[0] = (uint16_t)((S.mw[0] & 0x00FF) | (v << 8)); else S.mw[0] = (uint16_t)((S.mw[0] & 0xFF00) | v);
            S.mr[0] ^= 1;
            break;
        case 0xD800: S.mr[0] = 0; S.mr[1] = (v >> 4) & 1; S.mirq = 0; break;
        case 0xE800: mirror_from_reg(v & 3); break;
        case 0xF800: set_prg16(0, v & 0xF); break;
        default: break;
        }
        break;
    case 69:
        if (a < 0xA000) S.mr[0] = v & 0xF; else if (a < 0xC000) fme7_write(v);
        break;
    case 70: set_prg16(0, v >> 4); set_chr8(v & 0xF); break;
    case 71:
        if (a >= 0xC000) set_prg16(0, v & 0xF);
        else if (a >= 0x9000 && a < 0xA000) set_mirror((v >> 4) & 1);
        break;
    case 73:
        switch (a & 0xF000) {
        case 0x8000: S.mw[0] = (uint16_t)((S.mw[0] & 0xFFF0) | (v & 0xF)); break;
        case 0x9000: S.mw[0] = (uint16_t)((S.mw[0] & 0xFF0F) | ((v & 0xF) << 4)); break;
        case 0xA000: S.mw[0] = (uint16_t)((S.mw[0] & 0xF0FF) | ((v & 0xF) << 8)); break;
        case 0xB000: S.mw[0] = (uint16_t)((S.mw[0] & 0x0FFF) | ((v & 0xF) << 12)); break;
        case 0xC000: S.mr[0] = v & 7; S.mirq = 0; if (v & 2) S.mw[1] = S.mw[0]; break;
        case 0xD000: S.mirq = 0; S.mr[0] = (uint8_t)((S.mr[0] & ~2) | ((S.mr[0] & 1) << 1)); break;
        case 0xF000: set_prg16(0, v & 7); break;
        default: break;
        }
        break;
    case 75:
        switch (a & 0xF000) {
        case 0x8000: set_prg8(0, v & 0xF); break;
        case 0x9000: if (!hdr_four_screen) set_mirror((v & 1) ? MIR_H : MIR_V); S.mr[2] = v; vrc1_update(); break;
        case 0xA000: set_prg8(1, v & 0xF); break;
        case 0xC000: set_prg8(2, v & 0xF); break;
        case 0xE000: S.mr[0] = v; vrc1_update(); break;
        case 0xF000: S.mr[1] = v; vrc1_update(); break;
        default: break;
        }
        break;
    case 93: set_prg16(0, (v >> 4) & 7); break;
    case 94: set_prg16(0, (v >> 2) & 7); break;
    case 152: set_prg16(0, (v >> 4) & 7); set_chr8(v & 0xF); set_mirror((v >> 7) & 1); break;
    case 180: set_prg16(1, v & 7); break;
    default: break;
    }
}

#define DESK_PSRAM (256u * 0x4000u)
static int mapper_desk;
static uint8_t *desk_psram;

/* -device usb-kbd / usb-mouse / usb-midi / sd-card; "" = not plugged */
enum { ND_KBD, ND_MOUSE, ND_MIDI, ND_SD, ND_N };
static const char *nd_driver[ND_N] = {"usb-kbd", "usb-mouse", "usb-midi", "sd-card"};
static char nd_id[ND_N][32];
static int no_defaults;
static struct { char id[32], file[1024]; int ro; } drives[4];       /* -drive if=none,id=... */
static int ndrives;
#define HAS_ADAPTER (nd_id[ND_KBD][0] || nd_id[ND_MOUSE][0] || nd_id[ND_MIDI][0])
static int nespc_device_add(const char *spec, char *err, size_t en);

static void load_rom(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("could not open '%s': %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 16) die("'%s' is too small to be an iNES image", path);
    uint8_t *buf = malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) die("read error on '%s'", path);
    fclose(f);
    if (memcmp(buf, "NES\x1a", 4)) die("'%s' is not an iNES image (bad magic)", path);
    int prg16 = buf[4], chr8 = buf[5], f6 = buf[6], f7 = buf[7];
    mapper_id = (f6 >> 4) | (f7 & 0xF0);
    if ((f7 & 0x0C) == 0x08) {                                 /* NES 2.0: mapper bits 8-11, PRG/CHR size high nibbles */
        mapper_id |= (buf[8] & 0x0F) << 8;
        if ((buf[9] & 0x0F) != 0x0F) prg16 |= (buf[9] & 0x0F) << 8;
        if ((buf[9] >> 4) != 0x0F) chr8 |= (buf[9] >> 4) << 8;
    }
    hdr_mirror = (f6 & 1) ? MIR_V : MIR_H;
    hdr_four_screen = (f6 & 8) != 0;
    hdr_battery = (f6 & 2) != 0;
    hdr_pal = 0;
    if ((f7 & 0x0C) == 0x08) {                                 /* NES 2.0: byte 12 bits 0-1 = CPU/PPU timing */
        int t = buf[12] & 3;
        hdr_pal = t == 1;
        if (t == 3) logmsg("note: this ROM asks for Dendy timing, which is not emulated; using NTSC");
    } else if (!(buf[12] | buf[13] | buf[14] | buf[15])) {     /* iNES 1.0: byte 9 bit 0 (old dumps with junk in the header are ignored) */
        hdr_pal = buf[9] & 1;
    }
    nes_ram_size = 8192;
    if (mapper_id == 5) {                                      /* the MMC5 boards carry 8 to 64 KiB; default to 64 KiB when the header does not say */
        size_t sz_ram = 0;
        if ((f7 & 0x0C) == 0x08) {                              /* NES 2.0 byte 10: low nibble = volatile, high nibble = battery PRG-RAM (64 << n bytes) */
            int sh = (buf[10] >> 4) ? (buf[10] >> 4) : (buf[10] & 15);
            if (sh) sz_ram = (size_t)64 << sh;
        } else if (buf[8]) sz_ram = (size_t)buf[8] * 8192;
        nes_ram_size = sz_ram ? (sz_ram > 65536 ? 65536 : sz_ram) : 65536;
    }
    size_t off = 16 + ((f6 & 4) ? 512 : 0);
    prg_size = (size_t)prg16 * 16384;
    chr_size = (size_t)chr8 * 8192;
    if (!prg_size) die("'%s' has no PRG ROM", path);
    if (off + prg_size + chr_size > (size_t)sz) die("'%s' is truncated", path);
    mapper_desk = mapper_id == 773;
    if (mapper_desk && (prg_size < 0x8000 || prg_size > DESK_PSRAM)) die("mapper 773: PRG must be 32 KiB to 4 MiB");
    if (!mapper_find(mapper_id)) {
        char list[512] = "";
        for (size_t i = 0; i < sizeof mapper_list / sizeof *mapper_list; i++)
            snprintf(list + strlen(list), sizeof list - strlen(list), "%s%d", i ? " " : "", mapper_list[i].id);
        die("unsupported mapper %d (supported: %s)", mapper_id, list);
    }
    if (mapper_desk && !(desk_psram = calloc(1, DESK_PSRAM))) die("out of memory");
    rom_prg = malloc(prg_size);
    memcpy(rom_prg, buf + off, prg_size);
    if (chr_size) { rom_chr = malloc(chr_size); memcpy(rom_chr, buf + off + prg_size, chr_size); }
    else chr_is_ram = 1;
    chr_ram_size = mapper_id == 13 ? 16384 : 8192;
    mapper_a12 = mapper_id == 4 || mapper_id == 118 || mapper_id == 119;
    mapper_chr_hook = mapper_id == 9 || mapper_id == 10;
    mapper_audio = mapper_id == 24 || mapper_id == 26 || mapper_id == 5;
    mapper_mmc5 = mapper_id == 5;
    mapper_cycle = (mapper_id >= 21 && mapper_id <= 26) || mapper_id == 5 || mapper_id == 67 || mapper_id == 69 || mapper_id == 73;
    rom_crc = crc32_update(0, rom_prg, prg_size);
    if (chr_size) rom_crc = crc32_update(rom_crc, rom_chr, chr_size);
    free(buf);
    snprintf(rom_path, sizeof rom_path, "%s", path);
}

/* ------------------------------------------------------------------ */
/* NESPC: mapper 773 (Desk) cartridge, EverDrive MCU + SD card, and the */
/* USB keyboard/mouse adapter on controller port 2                      */
/* ------------------------------------------------------------------ */
enum { GR_DX, GR_DY, GR_W, GR_H, GR_SX, GR_SY, GR_FG, GR_BG, GR_KEY, GR_FLAGS, GR_CX0, GR_CY0, GR_CX1, GR_CY1 };


typedef struct { int16_t dx, dy; uint8_t btn; } MouseEv;
static struct {
    /* cartridge */
    uint8_t bank, menu_req;
    /* bitmap + blitter */
    uint8_t pix[240][256], pal[240][32];
    uint8_t r[14], mr[4], win, stream, sr[14], smr[4], row[64];
    int snum, srow, sper;
    /* adapter */
    uint32_t cur, loaded;
    int pending, n, strobe, up_on, up_bits, up_val, seq, rawkeys;
    uint8_t pkt[258]; int npkt;
    uint32_t q[512]; unsigned qh, qt;          /* (tag << 24 | payload) words waiting */
    MouseEv mq[256]; unsigned mh, mt;
    uint8_t mbtn_sent, mbtn_last;
    int wheel;
} D;

/* ---------- blitter (port of desk/tools/gfxmodel.py) ---------- */
static int gfx_w(void) { return D.r[GR_W] ? D.r[GR_W] : 256; }
static int gfx_h(void) { return D.r[GR_H] ? D.r[GR_H] : 256; }
static int gfx_row_ok(int y) { return y < 240 && y >= D.r[GR_CY0] && (!D.r[GR_CY1] || y < D.r[GR_CY1]); }
static int gfx_masked(int y, int x0, int x1)
{
    if ((D.r[GR_FLAGS] & 8) || D.mr[0] == D.mr[2] || y < D.mr[1] || (D.mr[3] && y >= D.mr[3])) return 0;
    return x1 >= D.mr[0] && (!D.mr[2] || x0 < D.mr[2]);
}
static int gfx_x_ok(int y, int x)
{
    return x < 256 && x >= D.r[GR_CX0] && (!D.r[GR_CX1] || x < D.r[GR_CX1]) && !gfx_masked(y, x, x);
}
static void gfx_put(int y, int x, int c) { D.pix[y][x] = (uint8_t)((D.r[GR_FLAGS] & 4) ? D.pix[y][x] ^ c : c); }
static int gfx_span_ok(int y, int d)
{
    int x0 = d * 8;
    return x0 + 7 >= D.r[GR_CX0] && (!D.r[GR_CX1] || x0 < D.r[GR_CX1]) && !gfx_masked(y, x0, x0 + 7);
}

static void gfx_start(int op)
{
    int w = gfx_w(), h = gfx_h(), dx = D.r[GR_DX];
    int last = dx + w - 1 > 255 ? 255 : dx + w - 1;
    if (op == 1 || op == 5) {                                  /* FILL, PAL */
        for (int rr = 0; rr < h; rr++) {
            int y = D.r[GR_DY] + rr;
            if (!gfx_row_ok(y)) continue;
            if (op == 1) { for (int x = dx; x < dx + w; x++) if (gfx_x_ok(y, x)) gfx_put(y, x, D.r[GR_FG] & 3); }
            else for (int d = dx >> 3; d <= last >> 3; d++) if (gfx_span_ok(y, d)) D.pal[y][d] = D.r[GR_FG] & 3;
        }
    } else if (op == 2) {                                      /* COPY */
        for (int k = 0; k < h; k++) {
            int rr = D.r[GR_DY] > D.r[GR_SY] ? h - 1 - k : k;
            int ys = D.r[GR_SY] + rr, y = D.r[GR_DY] + rr, sx = D.r[GR_SX];
            uint8_t src[768] = {0}, spal[96] = {0};
            if (ys < 240) { memcpy(src, D.pix[ys], 256); memcpy(spal, D.pal[ys], 32); }
            if (!gfx_row_ok(y)) continue;
            for (int x = dx; x < dx + w; x++) {
                if (!gfx_x_ok(y, x)) continue;
                int c = src[sx + x - dx];
                if (!((D.r[GR_FLAGS] & 2) && c == (D.r[GR_KEY] & 3))) gfx_put(y, x, c);
            }
            if (D.r[GR_FLAGS] & 16)
                for (int d = dx >> 3; d <= last >> 3; d++)
                    if (gfx_span_ok(y, d)) D.pal[y][d] = spal[(sx + (d * 8 > dx ? d * 8 : dx) - dx) >> 3];
        }
    } else {                                                   /* EXPAND, IMAGE: rows stream through DATA */
        D.stream = (uint8_t)op; D.srow = D.snum = 0;
        D.sper = ((w + 7) >> 3) * (op == 4 ? 2 : 1);
        memcpy(D.sr, D.r, sizeof D.r); memcpy(D.smr, D.mr, sizeof D.mr);
        D.r[GR_DX] = (uint8_t)(D.r[GR_DX] + D.r[GR_W]);
    }
}

static void gfx_feed(uint8_t v)
{
    D.row[D.snum++] = v;
    if (D.snum < D.sper) return;
    uint8_t live[14], lm[4];                                   /* draw with the registers as they were at the start */
    memcpy(live, D.r, sizeof live); memcpy(lm, D.mr, sizeof lm);
    memcpy(D.r, D.sr, sizeof live); memcpy(D.mr, D.smr, sizeof lm);
    int y = D.r[GR_DY] + D.srow, w = gfx_w(), h = gfx_h(), f = D.r[GR_FLAGS];
    if (gfx_row_ok(y))
        for (int k = 0; k < w; k++) {
            int x = D.r[GR_DX] + k, c;
            if (!gfx_x_ok(y, x)) continue;
            if (D.stream == 3) {
                int bit = (D.row[k >> 3] >> (7 - (k & 7))) & 1;
                if (!bit && (f & 1)) continue;
                c = D.r[bit ? GR_FG : GR_BG] & 3;
            } else {
                c = ((D.row[2 * (k >> 3)] >> (7 - (k & 7))) & 1) | (((D.row[2 * (k >> 3) + 1] >> (7 - (k & 7))) & 1) << 1);
                if ((f & 2) && c == (D.r[GR_KEY] & 3)) continue;
            }
            gfx_put(y, x, c);
        }
    memcpy(D.r, live, sizeof live); memcpy(D.mr, lm, sizeof lm);
    D.snum = 0;
    if (++D.srow == h) D.stream = 0;
}

static void gfx_wr(uint16_t a, uint8_t v)
{
    if (a >= 0x5800 && a < 0x6000) {
        unsigned u = ((unsigned)D.win << 11) | (a & 0x7FF);
        if (u < 0x3C00) {
            for (int i = 0, y = (u >> 1) >> 5, x0 = ((u >> 1) & 31) * 8; i < 8; i++)
                D.pix[y][x0 + i] = (uint8_t)((D.pix[y][x0 + i] & ~(1 << (u & 1))) | (((v >> (7 - i)) & 1) << (u & 1)));
        } else if (u >= 0x4000 && u < 0x5E00) D.pal[(u - 0x4000) >> 5][(u - 0x4000) & 31] = v & 3;
    } else if (a == 0x502E) { if (!D.stream && (v & 7) >= 1 && (v & 7) <= 5) gfx_start(v & 7); }
    else if (a == 0x502F) { if (D.stream) gfx_feed(v); }
    else if (a >= 0x5020 && a < 0x502E) D.r[a - 0x5020] = v;
    else if (a == 0x5030) D.win = v & 15;
    else if (a >= 0x5031 && a <= 0x5034) D.mr[a - 0x5031] = v;
}

static uint8_t gfx_rd(uint16_t a)
{
    unsigned u = ((unsigned)D.win << 11) | (a & 0x7FF);
    if (u < 0x3C00) {
        uint8_t v = 0;
        for (int i = 0, y = (u >> 1) >> 5, x0 = ((u >> 1) & 31) * 8; i < 8; i++)
            v |= (uint8_t)(((D.pix[y][x0 + i] >> (u & 1)) & 1) << (7 - i));
        return v;
    }
    if (u >= 0x4000 && u < 0x5E00) return D.pal[(u - 0x4000) >> 5][(u - 0x4000) & 31];
    return 0xFF;
}

/* ---------- SD card (a host folder) and the MCU FIFO ---------- */
static char sd_root[1024];
static int sd_ro;
typedef struct { char name[256]; int dir; uint32_t size; } SdEnt;
static struct {
    uint8_t in[2048]; int nin;
    uint8_t *tx; size_t txh, txn, txcap;
    uint8_t status, mode;
    uint8_t *file; size_t len, cap, pos;
    char path[2048];
    uint32_t wr_left;
    SdEnt *list; int nlist;
    long rtc_off;
} M;

static void mcu_tx(const void *p, size_t n)
{
    if (M.txh == M.txn) M.txh = M.txn = 0;
    if (M.txn + n > M.txcap) { M.txcap = (M.txn + n) * 2 + 1024; M.tx = realloc(M.tx, M.txcap); if (!M.tx) die("out of memory"); }
    memcpy(M.tx + M.txn, p, n); M.txn += n;
}
static void mcu_tx1(uint8_t v) { mcu_tx(&v, 1); }

/* guest path -> host path: FAT ignores case, and ".." never leaves the card */
static int sd_path(const uint8_t *g, size_t n, char *out, size_t on)
{
    if (!sd_root[0]) return -1;
    char tmp[1024], *save = NULL;
    if (n >= sizeof tmp) return -1;
    memcpy(tmp, g, n); tmp[n] = 0;
    snprintf(out, on, "%s", sd_root);
    for (char *c = strtok_r(tmp, "/", &save); c; c = strtok_r(NULL, "/", &save)) {
        if (!strcmp(c, ".") || !strcmp(c, "..")) return -1;
        char real[256];
        snprintf(real, sizeof real, "%s", c);
        DIR *d = opendir(out);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)))
                if (!strcasecmp(e->d_name, c)) { snprintf(real, sizeof real, "%s", e->d_name); if (!strcmp(real, c)) break; }
            closedir(d);
        }
        size_t l = strlen(out);
        if (l + strlen(real) + 2 > on) return -1;
        snprintf(out + l, on - l, "/%s", real);
    }
    return 0;
}
static int sd_isdir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }
static int sd_isfile(const char *p) { struct stat st; return !stat(p, &st) && S_ISREG(st.st_mode); }
static int sd_parent_ok(const char *p)
{
    char d[2048];
    snprintf(d, sizeof d, "%s", p);
    char *s = strrchr(d, '/');
    if (s) *s = 0;
    return sd_isdir(d);
}
static int sd_cmp(const void *a, const void *b)
{
    const SdEnt *x = a, *y = b;
    return x->dir != y->dir ? y->dir - x->dir : strcasecmp(x->name, y->name);
}
static void sd_list(const char *p)
{
    int cap = 0;
    free(M.list); M.list = NULL; M.nlist = 0;
    DIR *d = opendir(p);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char f[2400]; struct stat st;
        snprintf(f, sizeof f, "%s/%s", p, e->d_name);
        if (stat(f, &st)) continue;
        if (M.nlist == cap) { cap = cap * 2 + 32; M.list = realloc(M.list, (size_t)cap * sizeof *M.list); if (!M.list) die("out of memory"); }
        SdEnt *x = &M.list[M.nlist++];
        snprintf(x->name, sizeof x->name, "%s", e->d_name);
        x->dir = S_ISDIR(st.st_mode); x->size = x->dir ? 0 : (uint32_t)st.st_size;
    }
    closedir(d);
    if (M.nlist) qsort(M.list, (size_t)M.nlist, sizeof *M.list, sd_cmp);
}
static void sd_rec(const SdEnt *e, unsigned maxlen)
{
    unsigned n = (unsigned)strlen(e->name);
    if (n > maxlen) n = maxlen;
    uint8_t h[12] = {0};
    for (int i = 0; i < 4; i++) h[1 + i] = (uint8_t)(e->size >> (8 * i));
    h[9] = e->dir ? 0x10 : 0x20; h[10] = (uint8_t)n; h[11] = (uint8_t)(n >> 8);
    mcu_tx(h, 12); mcu_tx(e->name, n);
}
static int sd_store(const char *p, const uint8_t *d, size_t n)
{
    if (sd_ro) return 7;
    FILE *f = fopen(p, "wb");
    if (!f) return 7;
    int ok = !n || fwrite(d, 1, n, f) == n;
    return (fclose(f) || !ok) ? 1 : 0;
}
static uint8_t *sd_load(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    *n = 0;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = sz >= 0 && sz < (64 << 20) ? malloc((size_t)sz + 1) : NULL;
    if (b) *n = fread(b, 1, (size_t)sz, f);
    fclose(f);
    return b;
}
static void sd_close(void)
{
    if (M.mode & 2) { int r = sd_store(M.path, M.file, M.len); if (r) M.status = (uint8_t)r; }
    free(M.file); M.file = NULL; M.len = M.cap = M.pos = 0; M.mode = 0;
}
static void sd_open(int mode, const char *p)
{
    sd_close();
    int isf = sd_isfile(p);
    if (mode & 2) {
        if (sd_ro) { M.status = 7; return; }
        if (!sd_parent_ok(p)) { M.status = 5; return; }
        if (sd_isdir(p)) { M.status = 7; return; }
        if ((mode & 4) && isf) { M.status = 8; return; }
        if (!isf && !(mode & (4 | 8 | 16))) { M.status = 4; return; }
    } else if (!isf) { M.status = 4; return; }
    size_t n = 0;
    uint8_t *b = isf && !(mode & 8) ? sd_load(p, &n) : NULL;
    M.file = b; M.len = M.cap = n; M.pos = 0; M.mode = (uint8_t)mode; M.status = 0;
    snprintf(M.path, sizeof M.path, "%s", p);
}
static uint8_t bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
static int unbcd(uint8_t v) { return (v >> 4) * 10 + (v & 15); }

static uint32_t le(const uint8_t *p, int n) { uint32_t v = 0; for (int i = 0; i < n; i++) v |= (uint32_t)p[i] << (8 * i); return v; }

/* runs the command in M.in once all of it has arrived; returns 1 when done with the buffer */
static int mcu_exec(void)
{
    const uint8_t *a = M.in + 4;
    int n = M.nin - 4;
    char p[2048], p2[2048];
#define NEED(k) do { if (n < (int)(k)) return 0; } while (0)
#define PATH_AT(o, out, ok) do { NEED((o) + 2); unsigned l_ = le(a + (o), 2); if (l_ > 512) return 1; NEED((o) + 2 + (int)l_); ok = !sd_path(a + (o) + 2, l_, out, sizeof out); } while (0)
    int ok, ok2;
    switch (M.in[2]) {
    case 0x10: mcu_tx1(M.status); mcu_tx1(0xA5); return 1;
    case 0x14: {
        time_t t = time(NULL) + M.rtc_off;
        struct tm m; localtime_r(&t, &m);
        uint8_t r[6] = {bcd(m.tm_year % 100), bcd(m.tm_mon + 1), bcd(m.tm_mday), bcd(m.tm_hour), bcd(m.tm_min), bcd(m.tm_sec % 60)};
        mcu_tx(r, 6); return 1;
    }
    case 0x15: {                                               /* set the clock: kept as an offset from the host's */
        NEED(6);
        time_t now = time(NULL);
        struct tm m = {0};
        m.tm_year = 100 + unbcd(a[0]); m.tm_mon = unbcd(a[1]) - 1; m.tm_mday = unbcd(a[2]);
        m.tm_hour = unbcd(a[3]); m.tm_min = unbcd(a[4]); m.tm_sec = unbcd(a[5]); m.tm_isdst = -1;
        M.rtc_off = (long)(mktime(&m) - now); return 1;
    }
    case 0x26: { uint8_t r[64] = {0}; r[28] = 1; mcu_tx(r, 64); return 1; }
    case 0xC5:
        PATH_AT(1, p, ok);
        if (ok && sd_isdir(p)) { sd_list(p); M.status = 0; } else { M.nlist = 0; M.status = 5; }
        return 1;
    case 0xC6: mcu_tx1((uint8_t)M.nlist); mcu_tx1((uint8_t)(M.nlist >> 8)); return 1;
    case 0xC8: {
        NEED(6);
        unsigned first = le(a, 2), cnt = le(a + 2, 2), maxl = le(a + 4, 2);
        if (cnt > 32) { mcu_tx1(0x82); return 1; }
        for (unsigned i = first; i < first + cnt && i < (unsigned)M.nlist; i++) sd_rec(&M.list[i], maxl);
        return 1;
    }
    case 0xC9:
        PATH_AT(1, p, ok);
        if (ok) sd_open(a[0], p); else M.status = 5;
        return 1;
    case 0xCF: {
        NEED(4);
        uint32_t off = le(a, 4);
        if (M.mode && off <= M.len) { M.pos = off; M.status = 0; } else M.status = 9;
        return 1;
    }
    case 0xCA: {
        NEED(4);
        uint32_t len = le(a, 4);
        if (!(M.mode & 1) || len > 512 || M.pos + len > M.len) { mcu_tx1(9); return 1; }
        mcu_tx1(0); if (len) mcu_tx(M.file + M.pos, len);
        M.pos += len; return 1;
    }
    case 0xCC:
        NEED(4);
        M.status = 0; M.wr_left = le(a, 4);
        if (M.wr_left && !(M.mode & 2)) { M.wr_left = 0; M.status = 7; mcu_tx1(7); }
        else if (M.wr_left) mcu_tx1(0);
        return 1;
    case 0xCE: M.status = M.mode ? 0 : 9; sd_close(); return 1;
    case 0xD0: {
        PATH_AT(0, p, ok);
        struct stat st;
        if (ok && !stat(p, &st)) {
            SdEnt e;
            const char *s = strrchr(p, '/');
            snprintf(e.name, sizeof e.name, "%.255s", s ? s + 1 : p);
            e.dir = S_ISDIR(st.st_mode); e.size = e.dir ? 0 : (uint32_t)st.st_size;
            sd_rec(&e, 255);
        } else mcu_tx1(4);
        return 1;
    }
    case 0xD2:
        PATH_AT(0, p, ok);
        if (!ok) M.status = 5;
        else if (sd_isdir(p) || sd_isfile(p)) M.status = 8;
        else if (!sd_parent_ok(p)) M.status = 5;
        else M.status = (sd_ro || mkdir(p, 0755)) ? 7 : 0;
        return 1;
    case 0xD3:
        PATH_AT(0, p, ok);
        if (!ok || !strcmp(p, sd_root) || (!sd_isdir(p) && !sd_isfile(p))) M.status = 4;
        else M.status = (sd_ro || remove(p)) ? 7 : 0;
        return 1;
    case 0xD6: {
        PATH_AT(1, p, ok);
        unsigned o = 3 + le(a + 1, 2);
        PATH_AT(o, p2, ok2);
        if (!ok || !sd_isfile(p)) M.status = 4;
        else if (!ok2 || !sd_parent_ok(p2)) M.status = 5;
        else if ((a[0] & 4) && (sd_isfile(p2) || sd_isdir(p2))) M.status = 8;
        else {
            size_t l; uint8_t *b = sd_load(p, &l);
            M.status = (uint8_t)(b ? sd_store(p2, b, l) : 1);
            free(b);
        }
        return 1;
    }
    case 0x19: {                                               /* memory read: nothing to show, zeros */
        NEED(9);
        uint32_t len = le(a + 4, 4);
        for (uint32_t i = 0; i < len && i < 65536; i++) mcu_tx1(0);
        return 1;
    }
    case 0x1A: { NEED(9); uint32_t len = le(a + 4, 4); if (len > 1500) return 1; NEED(9 + (int)len); return 1; }
    case 0x1B: NEED(9); return 1;
    case 0x22: { NEED(2); unsigned len = le(a, 2); if (len > 1500) return 1; NEED(2 + (int)len); return 1; }
    case 0x1F: logmsg("nespc: launching ROMs from the desktop (FPGA reload) is not emulated; restarting Desk"); D.menu_req = 1; return 1;
    default: logmsg("nespc: MCU command 0x%02x is not emulated", M.in[2]); return 1;
    }
#undef NEED
#undef PATH_AT
}

static void mcu_rx(uint8_t v)
{
    if (M.wr_left) {                                           /* file data, acknowledged per 1 KiB */
        if (M.pos >= M.cap) {
            M.cap = M.cap * 2 + 4096;
            if (M.cap > (64u << 20) || !(M.file = realloc(M.file, M.cap))) die("SD file too large");
        }
        M.file[M.pos++] = v;
        if (M.pos > M.len) M.len = M.pos;
        M.wr_left--;
        if (M.wr_left && ++M.nin == 1024) { M.nin = 0; mcu_tx1(0); }
        if (!M.wr_left) M.nin = 0;
        return;
    }
    if (M.nin >= (int)sizeof M.in) M.nin = 0;
    M.in[M.nin++] = v;
    if (M.in[0] != '+' || (M.nin == 2 && v != ('+' ^ 0xFF)) || (M.nin == 4 && v != (M.in[2] ^ 0xFF))) { M.nin = 0; return; }
    if (M.nin >= 4 && mcu_exec()) M.nin = 0;
}

static void sd_attach(const char *spec, int ro)
{
    if (!strncmp(spec, "fat:", 4)) spec += 4;
    if (!strncmp(spec, "floppy:", 7)) spec += 7;
    if (!strncmp(spec, "rw:", 3)) spec += 3;
    if (!sd_isdir(spec)) die("-drive if=sd: '%s' is not a folder (raw card images are not supported; use file=fat:rw:<folder>)", spec);
    snprintf(sd_root, sizeof sd_root, "%s", spec);
    sd_ro = ro;
    static const char *dirs[] = {"", "/apps", "/menu", "/desktop", "/games", "/trash", "/system"};
    for (size_t i = 0; !ro && i < sizeof dirs / sizeof *dirs; i++) {
        char p[1200];
        snprintf(p, sizeof p, "%s/nespc%s", sd_root, dirs[i]);
        if (mkdir(p, 0755) && errno != EEXIST) die("cannot create '%s': %s", p, strerror(errno));
    }
}

/* ---------- USB adapter on port 2 (port of nesemu.py's Adapter) ---------- */
static uint32_t adp_word(unsigned tag, uint32_t payload)
{
    return 0x4Bu | (uint32_t)(tag | (D.seq & 15)) << 8 | payload << 16;
}
static void adp_push(unsigned tag, unsigned payload)
{
    if (D.qt - D.qh < 512) D.q[D.qt++ % 512] = (uint32_t)tag << 24 | payload;
}
static void adp_mouse(int dx, int dy, int btn)
{
    if (D.mt != D.mh) {                                        /* merge motion, never a button change */
        MouseEv *e = &D.mq[(D.mt - 1) % 256];
        if (e->btn == btn) { e->dx = (int16_t)(e->dx + dx); e->dy = (int16_t)(e->dy + dy); return; }
    } else if (!dx && !dy && btn == D.mbtn_last) return;
    if (D.mt - D.mh < 256) { D.mq[D.mt++ % 256] = (MouseEv){(int16_t)dx, (int16_t)dy, (uint8_t)btn}; D.mbtn_last = (uint8_t)btn; }
}
static void adp_serve(void)
{
    if (D.pending) return;
    if (D.qh != D.qt) {
        uint32_t e = D.q[D.qh++ % 512];
        D.seq++; D.cur = adp_word(e >> 24, e & 0xFFFFFF);
    } else if (D.wheel) {
        int n = D.wheel > 127 ? 127 : D.wheel < -127 ? -127 : D.wheel;
        D.wheel -= n; D.seq++; D.cur = adp_word(0x80, (uint32_t)(n & 0xFF));
    } else if (D.mh != D.mt) {
        MouseEv *e = &D.mq[D.mh % 256];
        int dx = e->dx > 63 ? 63 : e->dx < -63 ? -63 : e->dx, dy = e->dy > 63 ? 63 : e->dy < -63 ? -63 : e->dy;
        e->dx = (int16_t)(e->dx - dx); e->dy = (int16_t)(e->dy - dy);
        int b = e->btn;
        if (!e->dx && !e->dy) D.mh++;
        D.seq++;
        D.cur = adp_word(0xB0, (uint32_t)(((b & 1) << 7) | (dx & 0x7F)) | (uint32_t)((((b >> 1) & 1) << 7) | (dy & 0x7F)) << 8);
    } else return;
    D.pending = 1;
}
static void adp_link(uint8_t b)
{
    if (D.npkt < (int)sizeof D.pkt) D.pkt[D.npkt++] = b;
    if (D.npkt >= 2 && D.npkt == 2 + D.pkt[1]) {
        if (D.pkt[0] == 1) for (int i = 2; i < D.npkt; i++) adp_push(0xC0, D.pkt[i]);
        else if (D.pkt[0] == 2 && D.pkt[1] == 1) D.rawkeys = D.pkt[2] & 1;
        D.npkt = 0;
    }
}
static void adp_write(uint8_t v)
{
    if ((v & 1) && !D.up_on) { D.loaded = D.cur; D.n = 0; }
    D.strobe = v & 1;
    adp_serve();
}
static uint8_t adp_lines(int r)
{
    static const uint8_t byte3[8] = {26, 24, 25, 29, 27, 28, 30, 31};
    uint32_t w = D.loaded, s = 0;
    for (int i = 0; i < 8; i++) {
        s |= ((w >> (8 + i)) & 1) << (3 * i);
        s |= ((w >> (16 + i)) & 1) << (3 * i + 1);
        s |= ((w >> i) & 1) << (3 * i + 2);
        s |= ((w >> (24 + i)) & 1) << byte3[i];
    }
    unsigned g = (s >> (3 * r)) & 7;
    return (uint8_t)(((g & 1) << 3) | (((g >> 1) & 1) << 4) | ((g >> 2) & 1));
}
static uint8_t adp_read(void)
{
    if (D.up_on) {                                             /* an upstream byte on OUT0, LSB first */
        D.up_val |= D.strobe << D.up_bits;
        if (++D.up_bits == 8) { adp_link((uint8_t)D.up_val); D.up_on = 0; D.n = D.strobe ? 0 : 11; D.loaded = D.cur; }
        return 1;
    }
    if (D.strobe) { D.up_on = 1; D.up_bits = D.up_val = 0; return adp_lines(0); }
    if (D.n >= 11) return 0x19;
    uint8_t v = adp_lines(D.n++);
    if (D.n == 11 && D.loaded == D.cur && D.pending) { D.cur = adp_word(0xA0, 0); D.pending = 0; }
    adp_serve();
    return v;
}

/* VNC keysym -> what usbadapter/src/keymap.c would send */
static void adp_key(uint32_t ks, int down)
{
    static int shift, ctrl, alt, gui_armed;
    if ((ks & 0xff000000u) == 0x01000000u) ks &= 0x00ffffffu;
    int usage = 0;
    if (ks >= 'a' && ks <= 'z') usage = 4 + (int)ks - 'a';
    else if (ks >= 'A' && ks <= 'Z') usage = 4 + (int)ks - 'A';
    else if (ks >= '1' && ks <= '9') usage = 0x1E + (int)ks - '1';
    else {
        static const struct { uint32_t k; uint8_t u; } u[] = {
            {'0', 0x27}, {0xff0d, 0x28}, {0xff1b, 0x29}, {0xff08, 0x2A}, {0xff09, 0x2B}, {' ', 0x2C}, {'-', 0x2D}, {'=', 0x2E},
            {'[', 0x2F}, {']', 0x30}, {'\\', 0x31}, {';', 0x33}, {'\'', 0x34}, {'`', 0x35}, {',', 0x36}, {'.', 0x37}, {'/', 0x38},
            {0xff63, 0x49}, {0xff50, 0x4A}, {0xff55, 0x4B}, {0xffff, 0x4C}, {0xff57, 0x4D}, {0xff56, 0x4E}, {0xff53, 0x4F},
            {0xff51, 0x50}, {0xff54, 0x51}, {0xff52, 0x52}, {0xffe3, 0xE0}, {0xffe1, 0xE1}, {0xffe9, 0xE2}, {0xffeb, 0xE3},
            {0xffe4, 0xE4}, {0xffe2, 0xE5}, {0xffea, 0xE6}, {0xffec, 0xE7}};
        for (size_t i = 0; i < sizeof u / sizeof *u; i++) if (u[i].k == ks) usage = u[i].u;
        if (ks >= 0xffbe && ks <= 0xffc9) usage = 0x3A + (int)(ks - 0xffbe);
    }
    if (ks == 0xffe1 || ks == 0xffe2) shift = down;
    if (ks == 0xffe3 || ks == 0xffe4) ctrl = down;
    if (ks == 0xffe9 || ks == 0xffea || ks == 0xffe7) alt = down;
    if (D.rawkeys) { if (usage) adp_push(0x90, (unsigned)usage | (unsigned)(down != 0) << 8); return; }
    if (ks == 0xffeb || ks == 0xffec) {                        /* Windows key tapped alone: Start menu */
        if (down) gui_armed = 1; else if (gui_armed) { adp_push(0xE0, 2); gui_armed = 0; }
        return;
    }
    if (!down) return;
    gui_armed = 0;
    if (ks == 0xffc1 && alt) { adp_push(0xE0, 1); return; }
    if (ks == 0xffc9) { adp_push(0xE0, 3); return; }
    const char *seq = NULL;
    static const struct { uint32_t k; const char *s; } vt[] = {
        {0xff63, "\033[2~"}, {0xff50, "\033[H"}, {0xff55, "\033[5~"}, {0xffff, "\033[3~"}, {0xff57, "\033[F"}, {0xff56, "\033[6~"},
        {0xff53, "\033[C"}, {0xff51, "\033[D"}, {0xff54, "\033[B"}, {0xff52, "\033[A"}, {0xffbf, "\033OQ"}};
    for (size_t i = 0; i < sizeof vt / sizeof *vt; i++) if (vt[i].k == ks) seq = vt[i].s;
    if (ks == 0xffff && shift) seq = "\033[3;2~";
    if (seq) { while (*seq) adp_push(0xA0, (uint8_t)*seq++); return; }
    int c = 0;
    if (ks >= 0x20 && ks < 0x7f) c = (int)ks;
    else if (ks == 0xff0d || ks == 0xff8d) c = '\r';
    else if (ks == 0xff08 || ks == 0xff09 || ks == 0xff1b) c = (int)(ks & 0xff);
    else if (ks >= 0xffaa && ks <= 0xffb9) c = (int)(ks - 0xff80);
    if (!c) return;
    if (ctrl) { if (isalpha(c)) c &= 0x1f; else if (c >= '[' && c <= '_') c -= '@'; }
    if (alt) adp_push(0xA0, 0x1b);
    adp_push(0xA0, (unsigned)c);
}

/* ---------- MIDI keyboard on the adapter (port of usbadapter/src/midi.c) ---------- */
static int midi_fd = -1;
static uint8_t midi_held[128];
static void adp_note(int note, int vel)
{
    midi_held[note & 127] = vel != 0;
    adp_push(0xD0, (unsigned)((vel ? 0x80 : 0) | (note & 127)) | (unsigned)(vel & 127) << 8);
}
static void midi_byte(uint8_t b)
{
    static uint8_t st, d1; static int have;
    if (b >= 0xF8) return;                                     /* real-time bytes may arrive anywhere */
    if (b & 0x80) { st = b < 0xF0 ? b : 0; have = 0; return; }
    int t = st & 0xF0;
    if (!t || t == 0xC0 || t == 0xD0) return;
    if (!have) { d1 = b; have = 1; return; }
    have = 0;                                                  /* running status stays */
    if (t == 0x90) adp_note(d1, b);
    else if (t == 0x80) adp_note(d1, 0);
    else if (t == 0xB0 && (d1 == 120 || d1 == 123))
        for (int i = 0; i < 128; i++) if (midi_held[i]) adp_note(i, 0);
}
static void midi_open(const char *path)
{
    midi_fd = open(path, O_RDONLY | O_NONBLOCK);
    if (midi_fd < 0) die("-midi: cannot open '%s': %s", path, strerror(errno));
}
static void midi_poll(void)
{
    uint8_t b[96];                                             /* at most 32 notes a frame */
    ssize_t n = midi_fd < 0 ? 0 : read(midi_fd, b, sizeof b);
    for (ssize_t i = 0; i < n; i++) midi_byte(b[i]);
}

/* ---------- cartridge bus ---------- */
static uint8_t desk_rd(uint16_t a, uint8_t open, int live)
{
    if (a >= 0xC000) return desk_psram[0x4000 + (a & 0x3FFF)];
    if (a >= 0x8000) return desk_psram[(size_t)D.bank * 0x4000 + (a & 0x3FFF)];
    if (a >= 0x6000) return S.prg_ram[a & 0x1FFF];
    if (a >= 0x5800) return gfx_rd(a);
    if (a == 0x502E) return D.stream ? 0x80 : 0;
    if (a == 0x5007 || a == 0x5008) return 0;
    if (a == 0x40F0) return (live && M.txh < M.txn) ? M.tx[M.txh++] : 0;
    if (a == 0x40F1) return M.txh < M.txn ? 0 : 0x80;
    return open;
}
static void desk_wr(uint16_t a, uint8_t v)
{
    if (a >= 0xC000) return;
    if (a >= 0x8000) { if (D.bank) desk_psram[(size_t)D.bank * 0x4000 + (a & 0x3FFF)] = v; }
    else if (a >= 0x6000) S.prg_ram[a & 0x1FFF] = v;
    else if (a == 0x5010) D.bank = v;
    else if (a == 0x5007) D.menu_req = 1;
    else if (a >= 0x5020) gfx_wr(a, v);
    else if (a == 0x40F0) mcu_rx(v);
}
static void desk_power(void)
{
    memcpy(desk_psram, rom_prg, prg_size);
    memset(&D, 0, sizeof D);
    D.r[GR_CY1] = 240; D.n = 11;
    D.cur = D.loaded = 0x4Bu | 0xA0u << 8;
    sd_close();
    M.nin = 0; M.wr_left = 0; M.txh = M.txn = 0; M.status = 0;
}

/* ------------------------------------------------------------------ */
/* PPU                                                                  */
/* ------------------------------------------------------------------ */
static inline uint8_t chr_rd(uint16_t a)
{
    uint32_t off = S.chr_off[(a >> 10) & 7];
    uint8_t v = ((off & CHR_RAM_BIT) ? S.chr_ram : rom_chr)[(off & ~CHR_RAM_BIT) + (a & 0x3FF)];
    if (mapper_chr_hook) mapper_chr_fetch(a);
    return v;
}
static inline void chr_wr(uint16_t a, uint8_t v)
{
    uint32_t off = S.chr_off[(a >> 10) & 7];
    if (off & CHR_RAM_BIT) S.chr_ram[(off & ~CHR_RAM_BIT) + (a & 0x3FF)] = v;
}
static inline uint16_t nt_addr(uint16_t a) { return (uint16_t)((S.nt_map[(a >> 10) & 3] << 10) | (a & 0x3FF)); }

static uint8_t ppu_read(uint16_t a)
{
    a &= 0x3FFF;
    if (a < 0x2000) return chr_rd(a);
    if (a < 0x3F00) return S.nt[nt_addr(a)];
    uint8_t i = a & 0x1F;
    if (!(i & 3)) i &= 0x0F;
    return S.pal[i];
}
static void ppu_write(uint16_t a, uint8_t v)
{
    a &= 0x3FFF;
    if (a < 0x2000) chr_wr(a, v);
    else if (a < 0x3F00) S.nt[nt_addr(a)] = v;
    else {
        uint8_t i = a & 0x1F;
        if (!(i & 3)) i &= 0x0F;
        S.pal[i] = v & 0x3F;
    }
}

static void nmi_update(void) { }      /* the CPU samples the NMI line once per cycle in tick() */

#define PPU_BUS_DECAY 1000000u            /* CPU cycles (~0.55 s) before an unrefreshed open-bus bit reads 0 */
static void ppu_bus_set(uint8_t mask, uint8_t v)
{
    for (int b = 0; b < 8; b++)
        if (mask & (1 << b)) { S.busv_t[b] = (uint32_t)S.cycles; S.busv = (uint8_t)((S.busv & ~(1 << b)) | (v & (1 << b))); }
}
static uint8_t ppu_bus_get(void)
{
    for (int b = 0; b < 8; b++)
        if ((S.busv & (1 << b)) && (uint32_t)S.cycles - S.busv_t[b] > PPU_BUS_DECAY) S.busv &= (uint8_t)~(1 << b);
    return S.busv;
}

static int g_dmaw;
static inline int ppu_rendering(void) { return (S.mask & 0x18) && (S.scan < 240 || S.scan == nes_pre); }
static inline void inc_x(void);
static inline void inc_y(void);
static void v_inc_2007(void)
{
    if (ppu_rendering()) { inc_x(); inc_y(); }                 /* during rendering $2007 bumps coarse X and Y together */
    else S.v = (S.v + ((S.ctrl & 4) ? 32 : 1)) & 0x7FFF;
}

static uint8_t ppu_reg_rd(int r)
{
    uint8_t v;
    switch (r) {
    case 2:
        v = (S.status & 0xE0) | (ppu_bus_get() & 0x1F);
        if (S.scan == 241 && S.dot == 1) S.vbl_sup = 1;          /* read just before the flag would be set: it never gets set */
        S.status &= ~0x80;
        S.w = 0;
        nmi_update();
        ppu_bus_set(0xE0, v);
        return v;
    case 4:
        v = S.oam[S.oam_addr];
        if (ppu_rendering() && S.scan < 240 && S.dot >= 1 && S.dot <= 64) v = 0xFF;        /* secondary OAM is being cleared */
        else if ((S.oam_addr & 3) == 2) v &= 0xE3;
        ppu_bus_set(0xFF, v);
        return v;
    case 7: {
        uint16_t a = S.v & 0x3FFF;
        if (a >= 0x3F00) {
            v = ppu_read(a);
            if (S.mask & 1) v &= 0x30;
            v = (uint8_t)((v & 0x3F) | (ppu_bus_get() & 0xC0));
            S.rdbuf = ppu_read((uint16_t)(a - 0x1000));
            ppu_bus_set(0x3F, v);
        } else { v = S.rdbuf; S.rdbuf = ppu_read(a); ppu_bus_set(0xFF, v); }
        v_inc_2007();
        return v;
    }
    default: return ppu_bus_get();
    }
}

static void ppu_reg_wr(int r, uint8_t v)
{
    ppu_bus_set(0xFF, v);
    switch (r) {
    case 0: S.ctrl = v; S.t = (S.t & ~0x0C00) | ((v & 3) << 10); nmi_update(); break;
    case 1: S.mask = v; break;
    case 3: S.oam_addr = v; break;
    case 4:
        if (ppu_rendering() && !g_dmaw) { S.oam_addr = (uint8_t)(S.oam_addr + 4); break; }   /* no write while rendering, only a glitchy increment */
        if ((S.oam_addr & 3) == 2) v &= 0xE3;
        S.oam[S.oam_addr++] = v;
        break;
    case 5:
        if (!S.w) { S.t = (S.t & ~0x1F) | (v >> 3); S.fx = v & 7; S.w = 1; }
        else { S.t = (S.t & ~0x73E0) | ((v & 7) << 12) | ((v >> 3) << 5); S.w = 0; }
        break;
    case 6:
        if (!S.w) { S.t = (S.t & 0x00FF) | ((v & 0x3F) << 8); S.w = 1; }
        else { S.t = (S.t & 0xFF00) | v; S.v = S.t; S.w = 0; }
        break;
    case 7:
        ppu_write(S.v, v);
        v_inc_2007();
        break;
    default: break;
    }
}

static inline uint8_t rev8(uint8_t b)
{
    b = (uint8_t)((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = (uint8_t)((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = (uint8_t)((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

static void eval_sprites(int sc)
{
    int h = (S.ctrl & 0x20) ? 16 : 8, n = 0;
    S.spr_zero = 0;
    if (mapper_mmc5) mmc5_chr_select(0);
    for (int i = 0; i < 64; i++) {
        int row = sc - 1 - S.oam[i * 4];
        if (row < 0 || row >= h) continue;
        if (n == 8) { S.status |= 0x20; break; }
        uint8_t tile = S.oam[i * 4 + 1], attr = S.oam[i * 4 + 2], x = S.oam[i * 4 + 3];
        if (attr & 0x80) row = h - 1 - row;
        uint16_t addr;
        if (h == 8) addr = (uint16_t)(((S.ctrl & 0x08) ? 0x1000 : 0) + tile * 16 + row);
        else addr = (uint16_t)(((tile & 1) << 12) + (tile & 0xFE) * 16 + (row & 7) + ((row & 8) ? 16 : 0));
        uint8_t lo = chr_rd(addr), hi = chr_rd((uint16_t)(addr + 8));
        if (attr & 0x40) { lo = rev8(lo); hi = rev8(hi); }
        S.spr_x[n] = x; S.spr_attr[n] = attr; S.spr_lo[n] = lo; S.spr_hi[n] = hi;
        if (i == 0) S.spr_zero = 1;
        n++;
    }
    S.spr_n = (uint8_t)n;
}

static void fetch_tiles(void)
{
    uint16_t v = S.v;
    int cx = v & 31, cy = (v >> 5) & 31, nt = (v >> 10) & 3, fy = (v >> 12) & 7;
    uint16_t pbase = (S.ctrl & 0x10) ? 0x1000 : 0;
    if (mapper_mmc5) mmc5_chr_select(1);
    for (int k = 0; k < 2; k++) {
        int tx = cx + k, n = nt;
        if (tx > 31) { tx -= 32; n ^= 1; }
        uint16_t na = (uint16_t)(0x2000 | (n << 10) | (cy << 5) | tx);
        if (mapper_mmc5 && mmc5_bg_tile(((S.dot - 1) >> 3) + k, S.scan, n, na, cy, fy, &S.bg_lo[k], &S.bg_hi[k], &S.bg_pal[k])) continue;
        uint8_t tile = S.nt[nt_addr(na)];
        uint16_t aa = (uint16_t)(0x23C0 | (n << 10) | ((cy >> 2) << 3) | (tx >> 2));
        uint8_t at = S.nt[nt_addr(aa)];
        int sh = ((cy & 2) << 1) | (tx & 2);
        S.bg_pal[k] = (at >> sh) & 3;
        uint16_t pa = (uint16_t)(pbase + tile * 16 + fy);
        S.bg_lo[k] = chr_rd(pa);
        S.bg_hi[k] = chr_rd((uint16_t)(pa + 8));
    }
}

static void draw_pixel(int sc, int px)
{
    uint8_t bgp = 0, bgpal = 0, sp = 0, sattr = 0;
    int sidx = -1;
    if ((S.mask & 0x08) && (px >= 8 || (S.mask & 0x02))) {
        int sub = S.fx + (px & 7), k = sub >> 3, bit = 7 - (sub & 7);
        bgp = ((S.bg_lo[k] >> bit) & 1) | (((S.bg_hi[k] >> bit) & 1) << 1);
        bgpal = S.bg_pal[k];
    }
    if ((S.mask & 0x10) && (px >= 8 || (S.mask & 0x04))) {
        for (int j = 0; j < S.spr_n; j++) {
            int off = px - S.spr_x[j];
            if (off < 0 || off > 7) continue;
            int bit = 7 - off;
            uint8_t c = ((S.spr_lo[j] >> bit) & 1) | (((S.spr_hi[j] >> bit) & 1) << 1);
            if (c) { sp = c; sattr = S.spr_attr[j]; sidx = j; break; }
        }
    }
    if (mapper_desk && (S.mask & 0x08) && (px >= 8 || (S.mask & 0x02))) { bgp = D.pix[sc][px]; bgpal = D.pal[sc][px >> 3]; }   /* BG comes from the bitmap */
    if (sidx == 0 && S.spr_zero && bgp && px != 255 && (S.mask & 0x18) == 0x18)
        S.status |= 0x40;
    uint8_t col;
    if (!bgp && !sp) col = S.pal[0];
    else if (sp && (!bgp || !(sattr & 0x20))) col = S.pal[0x10 | ((sattr & 3) << 2) | sp];
    else col = S.pal[(bgpal << 2) | bgp];
    if (S.mask & 1) col &= 0x30;
    S.fb[sc * FBW + px] = col & 0x3F;
}

static inline void inc_x(void)
{
    if ((S.v & 31) == 31) { S.v &= ~31; S.v ^= 0x400; } else S.v++;
}
static inline void inc_y(void)
{
    if ((S.v & 0x7000) != 0x7000) { S.v += 0x1000; return; }
    S.v &= ~0x7000;
    int y = (S.v & 0x3E0) >> 5;
    if (y == 29) { y = 0; S.v ^= 0x800; }
    else if (y == 31) y = 0;
    else y++;
    S.v = (S.v & ~0x3E0) | (y << 5);
}

/* MMC3-style scanline counters watch PPU address line A12. The PPU here is not fetch-accurate, so its
   timeline is reproduced: background pattern fetches at dots 1-256 and 321-336 (A12 = BG table), sprite
   fetches at 257-320 (A12 = sprite table per slot; unused slots fetch tile $FF), NT/AT fetches in between
   with A12 low. A rising edge counts only after A12 was low for more than 3 CPU cycles (9 dots), like the M2 filter:
   the 9 low dots between one line's prefetch and the next line's first tile fetch must not count. */
static void a12_prepare(int sc)
{
    int h16 = (S.ctrl & 0x20) != 0, tb = (S.ctrl >> 3) & 1, n = 0;
    for (int j = 0; j < 8; j++) S.spr_a12[j] = (uint8_t)(h16 ? 1 : tb);
    if (!h16 || sc >= 239) return;
    for (int i = 0; i < 64 && n < 8; i++) {
        int row = sc - S.oam[i * 4];
        if (row >= 0 && row < 16) S.spr_a12[n++] = S.oam[i * 4 + 1] & 1;
    }
}
static void a12_step(int sc, int dt)
{
    int bg = (S.ctrl >> 4) & 1, level = 0;
    if (dt == 257) a12_prepare(sc);
    if (dt >= 1 && dt <= 256) level = (((dt - 1) & 7) >= 4) ? bg : 0;
    else if (dt >= 257 && dt <= 320) level = (((dt - 257) & 7) >= 4) ? S.spr_a12[(dt - 257) >> 3] : 0;
    else if (dt >= 321 && dt <= 336) level = (((dt - 321) & 7) >= 4) ? bg : 0;
    if (!level) { if (S.a12_low < 255) S.a12_low++; }
    else { if (S.a12_low >= 10) mapper_a12_clock(); S.a12_low = 0; }
}

static void ppu_tick(void)
{
    int rend = (S.mask & 0x18) != 0;
    int sc = S.scan, dt = S.dot;
    if (mapper_a12 && rend && (sc < 240 || sc == nes_pre)) a12_step(sc, dt);
    if (mapper_mmc5) mmc5_ppu_line(sc, dt, rend);
    if (sc < 240) {
        if (dt == 0) { if (rend) eval_sprites(sc); else S.spr_n = 0; }
        else if (dt <= 256) {
            int px = dt - 1;
            if (!(px & 7)) fetch_tiles();
            draw_pixel(sc, px);
        }
    }
    if (rend && (sc < 240 || sc == nes_pre)) {
        if (dt >= 1 && dt <= 256) {
            if (!(dt & 7)) inc_x();
            if (dt == 256) inc_y();
        }
        if (dt >= 257 && dt <= 320) S.oam_addr = 0;                      /* OAMADDR is forced to 0 during sprite fetches */
        if (dt == 257) S.v = (S.v & ~0x041F) | (S.t & 0x041F);
        if (sc == nes_pre && dt >= 280 && dt <= 304) S.v = (S.v & ~0x7BE0) | (S.t & 0x7BE0);
    }
    if (sc == 241 && dt == 1) { if (S.vbl_sup) S.vbl_sup = 0; else S.status |= 0x80; frame_ready = 1; S.frame++; }
    if (sc == nes_pre && dt == 1) { S.status &= ~0xE0; nmi_update(); }
    dt++;
    if (dt == 340 && sc == nes_pre && S.odd && rend && !nes_pal) dt++;       /* NTSC only: odd frames skip a dot */
    if (dt > 340) {
        dt = 0;
        if (++sc > nes_pre) { sc = 0; S.odd ^= 1; }
    }
    S.dot = dt;
    S.scan = sc;
}

/* ------------------------------------------------------------------ */
/* Bus + CPU                                                            */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* APU (2A03 sound): 2 pulse, triangle, noise, DMC                      */
/* ------------------------------------------------------------------ */
#define CPU_HZ g_cpu_hz
static int audio_on;
static unsigned audio_rate = 44100;
static void audio_emit(int16_t s);
static uint8_t bus_rd(uint16_t a);

static const uint8_t len_tab[32] = {10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
                                    12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30};
static const uint16_t noise_per_ntsc[16] = {4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068};
static const uint16_t noise_per_pal[16] = {4, 8, 14, 30, 60, 88, 118, 148, 188, 236, 354, 472, 708, 944, 1890, 3778};
static const uint16_t dmc_per_ntsc[16] = {428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54};
static const uint16_t dmc_per_pal[16] = {398, 354, 316, 298, 276, 236, 210, 198, 176, 148, 132, 118, 98, 78, 66, 50};
static const uint16_t *noise_tab = noise_per_ntsc, *dmc_tab = dmc_per_ntsc;
/* frame counter steps in CPU cycles: quarter, quarter+half, quarter, quarter+half(+IRQ), wrap (4-step); 5-step: ..., fifth step, wrap */
static uint32_t fc_s1 = 7457, fc_s2 = 14913, fc_s3 = 22371, fc_s4 = 29829, fc_w4 = 29830, fc_s5 = 37281, fc_w5 = 37282;
static const uint8_t duty_tab[4][8] = {{0, 1, 0, 0, 0, 0, 0, 0}, {0, 1, 1, 0, 0, 0, 0, 0},
                                       {0, 1, 1, 1, 1, 0, 0, 0}, {1, 0, 0, 1, 1, 1, 1, 1}};
static const uint8_t tri_tab[32] = {15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
                                    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
static float pulse_tab[31], tnd_tab[203];

static void apu_init_tables(void)
{
    for (int i = 0; i < 31; i++) pulse_tab[i] = i ? 95.52f / (8128.0f / (float)i + 100.0f) : 0;
    for (int i = 0; i < 203; i++) tnd_tab[i] = i ? 163.67f / (24329.0f / (float)i + 100.0f) : 0;
}

static void apu_reset(void)
{
    S.apu.no_lfsr = 1; S.apu.no_period = 4; S.apu.dmc_buf_empty = 1;
    S.apu.dmc_bits = 8; S.apu.dmc_silence = 1; S.apu.dmc_rate = dmc_tab[0];
}

static void env_clock(uint8_t *start, uint8_t *div, uint8_t *decay, uint8_t vol, uint8_t halt)
{
    if (*start) { *start = 0; *decay = 15; *div = vol; }
    else if (*div == 0) { *div = vol; if (*decay > 0) (*decay)--; else if (halt) *decay = 15; }
    else (*div)--;
}

static void apu_qframe(void)
{
    Apu *A = &S.apu;
    for (int i = 0; i < 2; i++)
        env_clock(&A->pl[i].env_start, &A->pl[i].env_div, &A->pl[i].env_decay, A->pl[i].vol, A->pl[i].halt);
    env_clock(&A->no_env_start, &A->no_env_div, &A->no_env_decay, A->no_vol, A->no_halt);
    if (A->tri_lin_reload) A->tri_lin = A->tri_lin_val;
    else if (A->tri_lin) A->tri_lin--;
    if (!A->tri_ctrl) A->tri_lin_reload = 0;
}

static void apu_hframe(void)
{
    Apu *A = &S.apu;
    for (int i = 0; i < 2; i++) {
        Pulse *p = &A->pl[i];
        if (!p->halt && p->length) p->length--;
        int change = p->reload >> p->sw_shift;
        int target = p->sw_neg ? p->reload - change - (i == 0 ? 1 : 0) : p->reload + change;
        if (target < 0) target = 0;
        if (p->sw_div == 0 && p->sw_en && p->sw_shift && p->reload >= 8 && target <= 0x7FF) p->reload = (uint16_t)target;
        if (p->sw_div == 0 || p->sw_reload) { p->sw_div = p->sw_per; p->sw_reload = 0; }
        else p->sw_div--;
    }
    if (!A->no_halt && A->no_len) A->no_len--;
    if (!A->tri_ctrl && A->tri_len) A->tri_len--;
}

static void dmc_fill(void)                 /* the sample buffer is empty: ask the CPU bus for the next byte */
{
    Apu *A = &S.apu;
    if (A->dmc_buf_empty && A->dmc_remaining && !S.dma_dmc) { S.dma_dmc = 1; S.dma_halt = 1; S.dma_dummy = 1; }
}
static void dmc_complete(uint8_t v)        /* DMA delivered a byte */
{
    Apu *A = &S.apu;
    A->dmc_buf = v;
    A->dmc_buf_empty = 0;
    A->dmc_addr = (uint16_t)((A->dmc_addr + 1) | 0x8000);
    if (A->dmc_remaining && --A->dmc_remaining == 0) {
        if (A->dmc_loop) { A->dmc_addr = A->dmc_addr_reg; A->dmc_remaining = A->dmc_len_reg; }
        else if (A->dmc_irq_en) A->dmc_irq = 1;
    }
}

static void dmc_clock(void)
{
    Apu *A = &S.apu;
    if (!A->dmc_silence) {
        if (A->dmc_shift & 1) { if (A->dmc_level <= 125) A->dmc_level += 2; }
        else if (A->dmc_level >= 2) A->dmc_level -= 2;
    }
    A->dmc_shift >>= 1;
    if (--A->dmc_bits == 0) {
        A->dmc_bits = 8;
        if (A->dmc_buf_empty) A->dmc_silence = 1;
        else { A->dmc_silence = 0; A->dmc_shift = A->dmc_buf; A->dmc_buf_empty = 1; dmc_fill(); }
    }
}

static void apu_write(uint16_t a, uint8_t v)
{
    Apu *A = &S.apu;
    Pulse *p = &A->pl[(a >> 2) & 1];
    switch (a) {
    case 0x4000: case 0x4004: p->duty = v >> 6; p->halt = (v >> 5) & 1; p->cv = (v >> 4) & 1; p->vol = v & 15; break;
    case 0x4001: case 0x4005:
        p->sw_en = v >> 7; p->sw_per = (v >> 4) & 7; p->sw_neg = (v >> 3) & 1; p->sw_shift = v & 7; p->sw_reload = 1;
        break;
    case 0x4002: case 0x4006: p->reload = (uint16_t)((p->reload & 0x700) | v); break;
    case 0x4003: case 0x4007:
        p->reload = (uint16_t)((p->reload & 0xFF) | ((v & 7) << 8));
        if (p->en) p->length = len_tab[v >> 3];
        p->seq = 0; p->env_start = 1;
        break;
    case 0x4008: A->tri_ctrl = v >> 7; A->tri_lin_val = v & 0x7F; break;
    case 0x400A: A->tri_reload = (uint16_t)((A->tri_reload & 0x700) | v); break;
    case 0x400B:
        A->tri_reload = (uint16_t)((A->tri_reload & 0xFF) | ((v & 7) << 8));
        if (A->tri_en) A->tri_len = len_tab[v >> 3];
        A->tri_lin_reload = 1;
        break;
    case 0x400C: A->no_halt = (v >> 5) & 1; A->no_cv = (v >> 4) & 1; A->no_vol = v & 15; break;
    case 0x400E: A->no_mode = v >> 7; A->no_period = noise_tab[v & 15]; break;
    case 0x400F: if (A->no_en) A->no_len = len_tab[v >> 3]; A->no_env_start = 1; break;
    case 0x4010:
        A->dmc_irq_en = v >> 7; A->dmc_loop = (v >> 6) & 1; A->dmc_rate = dmc_tab[v & 15];
        if (!A->dmc_irq_en) A->dmc_irq = 0;
        break;
    case 0x4011: A->dmc_level = v & 0x7F; break;
    case 0x4012: A->dmc_addr_reg = (uint16_t)(0xC000 | (v << 6)); break;
    case 0x4013: A->dmc_len_reg = (uint16_t)((v << 4) | 1); break;
    case 0x4015:
        A->pl[0].en = v & 1; A->pl[1].en = (v >> 1) & 1; A->tri_en = (v >> 2) & 1; A->no_en = (v >> 3) & 1;
        if (!A->pl[0].en) A->pl[0].length = 0;
        if (!A->pl[1].en) A->pl[1].length = 0;
        if (!A->tri_en) A->tri_len = 0;
        if (!A->no_en) A->no_len = 0;
        if (v & 0x10) {
            if (!A->dmc_remaining) {
                A->dmc_addr = A->dmc_addr_reg; A->dmc_remaining = A->dmc_len_reg;
                if (A->dmc_buf_empty) S.dmc_delay = (S.cycles & 1) ? 2 : 3;
            }
        } else A->dmc_remaining = 0;
        A->dmc_irq = 0;
        break;
    case 0x4017:
        A->fc_inhibit = (v >> 6) & 1;
        if (A->fc_inhibit) A->frame_irq = 0;
        S.fc_newv = v; S.fc_delay = (S.cycles & 1) ? 4 : 3;        /* the counter restarts a few cycles after the write */
        break;
    default: break;
    }
}

static uint8_t apu_status(void)
{
    Apu *A = &S.apu;
    uint8_t v = (uint8_t)((A->pl[0].length > 0) | ((A->pl[1].length > 0) << 1) | ((A->tri_len > 0) << 2) |
                          ((A->no_len > 0) << 3) | ((A->dmc_remaining > 0) << 4) | (A->frame_irq << 6) | (A->dmc_irq << 7));
    A->frame_irq = 0;
    return v;
}

static inline int pulse_out(const Pulse *p)
{
    if (!p->length || !duty_tab[p->duty][p->seq] || p->reload < 8) return 0;
    if (!p->sw_neg && p->reload + (p->reload >> p->sw_shift) > 0x7FF) return 0;
    return p->cv ? p->vol : p->env_decay;
}

static double mix_acc, mix_phase, hp_in, hp_out;
static int mix_n;

static void apu_tick(void)
{
    Apu *A = &S.apu;
    if (S.dmc_delay && --S.dmc_delay == 0) dmc_fill();
    if (A->tri_timer == 0) {
        A->tri_timer = A->tri_reload;
        if (A->tri_len && A->tri_lin) A->tri_seq = (A->tri_seq + 1) & 31;
    } else A->tri_timer--;
    if (A->no_timer == 0) {
        A->no_timer = (uint16_t)(A->no_period - 1);
        uint16_t b = (A->no_lfsr & 1) ^ ((A->no_lfsr >> (A->no_mode ? 6 : 1)) & 1);
        A->no_lfsr = (uint16_t)((A->no_lfsr >> 1) | (b << 14));
    } else A->no_timer--;
    A->odd ^= 1;
    if (!A->odd)
        for (int i = 0; i < 2; i++) {
            Pulse *p = &A->pl[i];
            if (p->timer == 0) { p->timer = p->reload; p->seq = (p->seq + 1) & 7; } else p->timer--;
        }
    if (A->dmc_timer == 0) { A->dmc_timer = (uint16_t)(A->dmc_rate - 1); dmc_clock(); } else A->dmc_timer--;

    if (S.fc_delay && --S.fc_delay == 0) {
        A->fc_mode = S.fc_newv >> 7;
        A->fc = 0;
        if (A->fc_mode) { apu_qframe(); apu_hframe(); }
    }
    A->fc++;
    if (!A->fc_mode) {
        if (A->fc == fc_s1 || A->fc == fc_s3) apu_qframe();
        else if (A->fc == fc_s2) { apu_qframe(); apu_hframe(); }
        else if (A->fc == fc_s4 - 1) { if (!A->fc_inhibit) A->frame_irq = 1; }
        else if (A->fc == fc_s4) { apu_qframe(); apu_hframe(); if (!A->fc_inhibit) A->frame_irq = 1; }
        else if (A->fc >= fc_w4) { A->fc = 0; if (!A->fc_inhibit) A->frame_irq = 1; }
    } else {
        if (A->fc == fc_s1 || A->fc == fc_s3) apu_qframe();
        else if (A->fc == fc_s2 || A->fc == fc_s5) { apu_qframe(); apu_hframe(); }
        else if (A->fc >= fc_w5) A->fc = 0;
    }

    if (audio_on) {
        int tri = tri_tab[A->tri_seq];
        int noise = (A->no_len && !(A->no_lfsr & 1)) ? (A->no_cv ? A->no_vol : A->no_env_decay) : 0;
        double o = pulse_tab[pulse_out(&A->pl[0]) + pulse_out(&A->pl[1])] + tnd_tab[3 * tri + 2 * noise + A->dmc_level];
        if (mapper_audio) o += mapper_audio_out();
        mix_acc += o; mix_n++;
        mix_phase += audio_rate;
        if (mix_phase >= CPU_HZ) {
            mix_phase -= CPU_HZ;
            double avg = mix_acc / mix_n;
            mix_acc = 0; mix_n = 0;
            double y = 0.9947 * (hp_out + avg - hp_in); /* ~37 Hz high-pass removes DC */
            hp_in = avg; hp_out = y;
            double v = y * 26000.0;
            audio_emit((int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
        }
    }
}

#ifndef STROBE_PHASE
#define STROBE_PHASE 1
#endif
static inline void sample_nmi(void)
{
    int st = (S.status & 0x80) != 0;
    if (!st && !S.vbl_sup && S.scan == 241 && S.dot == 1) st = 1;     /* NMI line leads the flag by a PPU dot or so */
    if (st && S.scan == nes_pre && S.dot == 1) st = 0;
    int nl = (S.ctrl & 0x80) && st;
    if (nl && !S.nmi_prev) S.need_nmi = 1;
    S.nmi_prev = (uint8_t)nl;
}
static inline void tick(void)
{
    /* end of the previous cycle: the CPU samples its interrupt lines */
    sample_nmi();
    int ir = (S.apu.frame_irq || S.apu.dmc_irq || S.mirq) && !(S.p & I_FLAG);
    if (S.br_quirk) { S.br_quirk = 0; if (ir && !S.run_irq) ir = 0; }
    S.run_irq = (uint8_t)ir;
    S.cycles++;
    if ((S.cycles & 1) == STROBE_PHASE) {
        S.strobe = S.strobe_w;
        if (S.strobe) { S.pad_shift[0] = pad_cur(0); S.pad_shift[1] = pad_cur(1); }
    }
    if (mapper_cycle) mapper_cpu_tick();
    apu_tick();
    ppu_tick(); ppu_tick(); ppu_tick();
    if (nes_pal && ++S.ppu_frac == 5) { S.ppu_frac = 0; ppu_tick(); }       /* PAL: 16 PPU dots per 5 CPU cycles */
}

/* ------------------------------------------------------------------ */
/* Zapper light gun (-device zapper-light-gun)                          */
/*                                                                      */
/* Plugs into a controller port in place of the joypad. Reads of $4016  */
/* (port 1) / $4017 (port 2) return                                     */
/*   bit 3  light sense, 0 = light seen, 1 = dark                       */
/*   bit 4  trigger,     1 = pulled                                     */
/* The photodiode is simulated from the frame buffer: a pixel near the  */
/* aim point counts as "light" when the beam drew it within the last    */
/* `persistence` scanlines and it is bright enough (luma >= threshold). */
/* ------------------------------------------------------------------ */
typedef struct {
    int present;
    char id[32];
    int port;                /* 1 or 2 */
    int radius;              /* pixels around the aim point seen by the sensor */
    int threshold;           /* 0..255 luma needed to count as light */
    int persistence;         /* scanlines the sensor stays lit after the beam passed */
    int release_ms;          /* trigger springs back after this long (0 = never) */
    int x, y;                /* aim point in NES pixels, -1 = pointing away from the screen */
    int btn;                 /* trigger button held by a VNC client */
    uint64_t press_frame;    /* host frame of the last press */
    uint64_t hold_until;     /* host frame: minimum pulse, so quick taps are not lost */
    uint64_t mon_until;      /* console frame: pulse requested from the monitor */
} Zapper;

static Zapper zapper[2];     /* indexed by port - 1 */
static uint64_t host_frames; /* frames run since power-on (host side, not in snapshots) */

#define LINE_DOTS 341
#define FRAME_DOTS (nes_lines * LINE_DOTS)

static uint8_t luma_tab[64];
static void zapper_init_luma(void)
{
    for (int i = 0; i < 64; i++) {
        uint32_t rgb = nes_rgb[i], r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
        luma_tab[i] = (uint8_t)((r * 299 + g * 587 + b * 114) / 1000);
    }
}

static int zapper_light(const Zapper *z)
{
    if (z->x < 0 || z->y < 0) return 0;
    long cur = (long)S.scan * LINE_DOTS + S.dot;   /* next dot the PPU will process */
    long win = (long)z->persistence * LINE_DOTS;
    int r = z->radius;
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy > r * r) continue;
            int px = z->x + dx, py = z->y + dy;
            if (px < 0 || px >= FBW || py < 0 || py >= FBH) continue;
            /* dots since the beam drew this pixel (it is drawn on dot px+1 of line py) */
            long el = cur - ((long)py * LINE_DOTS + px + 1);
            if (el <= 0) el += FRAME_DOTS;
            if (el > win) continue;
            if (luma_tab[S.fb[py * FBW + px] & 63] >= z->threshold) return 1;
        }
    return 0;
}

static int zapper_trigger(const Zapper *z)
{
    int on = 0;
    if (z->btn) {
        on = 1;
        /* the real trigger is a spring contact: it opens again shortly after a full pull */
        if (z->release_ms && host_frames >= z->press_frame + (uint64_t)((double)z->release_ms * g_fps / 1000.0 + 0.999)) on = 0;
    }
    if (host_frames < z->hold_until) on = 1;
    if (S.frame < z->mon_until) on = 1;
    return on;
}

static uint8_t zapper_read(const Zapper *z)
{
    return (uint8_t)((zapper_light(z) ? 0 : 0x08) | (zapper_trigger(z) ? 0x10 : 0));
}

static void zapper_release_all(void)
{
    for (int i = 0; i < 2; i++) zapper[i].btn = 0;
}

static uint8_t joy_rd(int i)                 /* bits 0-4 of $4016/$4017 (bits 5-7 are open bus) */
{
    uint8_t r;
    if (zapper[i].present) return (uint8_t)(zapper_read(&zapper[i]) & 0x1F);
    if (mapper_desk && HAS_ADAPTER && i == 1) return adp_read();
    if (S.strobe) r = pad_cur(i) & 1;
    else { r = S.pad_shift[i] & 1; S.pad_shift[i] = (uint8_t)((S.pad_shift[i] >> 1) | 0x80); }
    return r;
}

static uint8_t bus_rd(uint16_t a)
{
    uint8_t v;
    if (a < 0x2000) v = S.ram[a & 0x7FF];
    else if (a < 0x4000) v = ppu_reg_rd(a & 7);
    else if (a < 0x4020) {
        if (a == 0x4015) return (uint8_t)((apu_status() & 0xDF) | (S.cpu_bus & 0x20));   /* internal: does not refresh the data bus */
        if (a == 0x4016 || a == 0x4017) v = (uint8_t)((S.cpu_bus & 0xE0) | joy_rd(a & 1));
        else v = S.cpu_bus;
    }
    else if (mapper_desk) v = desk_rd(a, S.cpu_bus, 1);
    else if (mapper_mmc5) v = mmc5_rd(a, S.cpu_bus, 1);
    else if (a < 0x6000) v = S.cpu_bus;
    else if (a < 0x8000) v = S.prg_ram[a & 0x1FFF];
    else v = rom_prg[S.prg_off[(a >> 13) & 3] + (a & 0x1FFF)];
    S.cpu_bus = v;
    return v;
}

/* side-effect free read for the monitor */
static uint8_t bus_peek(uint16_t a)
{
    if (a < 0x2000) return S.ram[a & 0x7FF];
    if (mapper_desk && a >= 0x4020) return desk_rd(a, 0, 0);
    if (mapper_mmc5 && a >= 0x4020) return mmc5_rd(a, 0, 0);
    if (a < 0x6000) return 0;
    if (a < 0x8000) return S.prg_ram[a & 0x1FFF];
    return rom_prg[S.prg_off[(a >> 13) & 3] + (a & 0x1FFF)];
}

static void bus_wr(uint16_t a, uint8_t v)
{
    S.cpu_bus = v;
    if (a < 0x2000) S.ram[a & 0x7FF] = v;
    else if (a < 0x4000) ppu_reg_wr(a & 7, v);
    else if (a < 0x4020) {
        if ((a >= 0x4000 && a <= 0x4013) || a == 0x4015 || a == 0x4017) apu_write(a, v);
        else if (a == 0x4014) { S.dma_oam = 1; S.dma_page = v; S.dma_halt = 1; }
        else if (a == 0x4016) {
            S.strobe_w = v & 1;                       /* the latch only samples it every other cycle (see tick) */
            if (mapper_desk) adp_write(v);
        }
    } else if (mapper_desk) {
        desk_wr(a, v);
    } else if (mapper_mmc5) {
        mmc5_wr(a, v);
    } else if (a >= 0x8000) map_wr(a, v);
    else if (a >= 0x4020) {
        if (a >= 0x6000) S.prg_ram[a & 0x1FFF] = v;
        map_wr_low(a, v);
    }
}

/* DMA (OAM + DMC). The CPU is halted on its next read cycle; every cycle then belongs to the DMA unit:
   "get" cycles (even CPU cycle numbers) read, "put" cycles write or idle. The halted CPU keeps re-reading the
   address it was about to read (its side effects on $2002/$2007/$4015... are real). */
static inline int dma_get_cycle(void) { return ((S.cycles + 1) & 1) == 0; }

static uint8_t dma_read(uint16_t a, int internal)
{
    (void)internal;
    return bus_rd(a);
}

static void dma_run(uint16_t addr)
{
    int internal = (addr & 0xFFE0) == 0x4000;
    int skip = (addr == 0x4016 || addr == 0x4017);       /* controller reads are not repeated by the halt cycles */
    uint8_t val = 0;
    unsigned cnt = 0;                                    /* OAM DMA: 0..511, odd = a byte is waiting to be written */
    int oam = S.dma_oam;
    tick();                                              /* halt cycle */
    if (!skip) bus_rd(addr);
    S.dma_halt = 0;
    while (S.dma_dmc || oam) {
        int dmc_wait = S.dma_dummy;
        if (S.dma_halt) { S.dma_halt = 0; S.dma_dummy = 0; dmc_wait = 0; }   /* DMC request while already halted */
        int get = dma_get_cycle();
        tick();
        if (dmc_wait) { S.dma_dummy = 0; if (!skip) bus_rd(addr); continue; }   /* dummy cycle */
        if (get) {
            if (S.dma_dmc) {
                uint8_t v = dma_read((uint16_t)S.apu.dmc_addr, internal);
                S.dma_dmc = 0;
                dmc_complete(v);
            } else if (oam && !(cnt & 1)) {
                val = dma_read((uint16_t)((S.dma_page << 8) | (cnt >> 1)), internal);
                cnt++;
            } else if (!skip) bus_rd(addr);                                    /* alignment */
        } else {
            if (oam && (cnt & 1)) {
                g_dmaw = 1; ppu_reg_wr(4, val); g_dmaw = 0;
                if (++cnt == 512) { oam = 0; S.dma_oam = 0; }
            } else if (!skip) bus_rd(addr);
        }
    }
    S.dma_oam = 0;
}

static inline uint8_t rd(uint16_t a)
{
    if (S.dma_halt) dma_run(a);
    tick();
    return bus_rd(a);
}
static inline void wr(uint16_t a, uint8_t v) { tick(); bus_wr(a, v); }

static inline void set_zn(uint8_t v)
{
    S.p = (uint8_t)((S.p & ~(Z_FLAG | N_FLAG)) | (v ? 0 : Z_FLAG) | (v & 0x80));
}
static void push(uint8_t v) { wr((uint16_t)(0x100 | S.sp), v); S.sp--; }
static uint8_t pull(void) { S.sp++; return rd((uint16_t)(0x100 | S.sp)); }

enum { M_IMP, M_ACC, M_IMM, M_ZP, M_ZPX, M_ZPY, M_ABS, M_ABX, M_ABY, M_IZX, M_IZY };

/* effective address, with the dummy reads of the real addressing sequences.
   write: store/RMW (always do the "uncorrected address" dummy read); otherwise only when a page is crossed. */
static uint16_t get_ea(int mode, int write)
{
    uint16_t lo, hi, base, ea;
    uint8_t z;
    switch (mode) {
    case M_IMM: return S.pc++;
    case M_ZP: return rd(S.pc++);
    case M_ZPX: z = rd(S.pc++); rd(z); return (uint8_t)(z + S.x);
    case M_ZPY: z = rd(S.pc++); rd(z); return (uint8_t)(z + S.y);
    case M_ABS: lo = rd(S.pc++); hi = rd(S.pc++); return (uint16_t)(lo | (hi << 8));
    case M_ABX: case M_ABY: {
        uint8_t idx = mode == M_ABX ? S.x : S.y;
        lo = rd(S.pc++); hi = rd(S.pc++);
        base = (uint16_t)(lo | (hi << 8)); ea = (uint16_t)(base + idx);
        if (write || ((base ^ ea) & 0xFF00)) rd((uint16_t)((base & 0xFF00) | (ea & 0xFF)));
        return ea;
    }
    case M_IZX:
        z = rd(S.pc++); rd(z); z = (uint8_t)(z + S.x);
        lo = rd(z); hi = rd((uint8_t)(z + 1));
        return (uint16_t)(lo | (hi << 8));
    case M_IZY:
        z = rd(S.pc++);
        lo = rd(z); hi = rd((uint8_t)(z + 1));
        base = (uint16_t)(lo | (hi << 8)); ea = (uint16_t)(base + S.y);
        if (write || ((base ^ ea) & 0xFF00)) rd((uint16_t)((base & 0xFF00) | (ea & 0xFF)));
        return ea;
    }
    return 0;
}

/* SHA / SHX / SHY / TAS: the stored value is ANDed with (high byte of the base address + 1), and when the index
   crosses a page the high byte of the address written to becomes that value. */
static void sh_store(int mode, uint8_t reg)
{
    uint16_t lo, hi, base, ea;
    uint8_t idx = mode == M_ABX ? S.x : S.y, z;
    if (mode == M_IZY) {
        z = rd(S.pc++);
        lo = rd(z); hi = rd((uint8_t)(z + 1));
    } else { lo = rd(S.pc++); hi = rd(S.pc++); }
    base = (uint16_t)(lo | (hi << 8)); ea = (uint16_t)(base + idx);
    rd((uint16_t)((base & 0xFF00) | (ea & 0xFF)));
    uint8_t v = (uint8_t)(reg & ((base >> 8) + 1));
    if ((base ^ ea) & 0xFF00) ea = (uint16_t)((ea & 0xFF) | (v << 8));
    wr(ea, v);
}

static void do_adc(uint8_t m)
{
    unsigned s = S.a + m + (S.p & C_FLAG);
    S.p &= ~(C_FLAG | V_FLAG);
    if (s > 0xFF) S.p |= C_FLAG;
    if (~(S.a ^ m) & (S.a ^ s) & 0x80) S.p |= V_FLAG;
    S.a = (uint8_t)s;
    set_zn(S.a);
}
static void do_cmp(uint8_t r, uint8_t m)
{
    S.p = (uint8_t)((S.p & ~C_FLAG) | (r >= m ? C_FLAG : 0));
    set_zn((uint8_t)(r - m));
}
static uint8_t do_asl(uint8_t v) { S.p = (uint8_t)((S.p & ~C_FLAG) | (v >> 7)); v <<= 1; set_zn(v); return v; }
static uint8_t do_lsr(uint8_t v) { S.p = (uint8_t)((S.p & ~C_FLAG) | (v & 1)); v >>= 1; set_zn(v); return v; }
static uint8_t do_rol(uint8_t v)
{
    uint8_t c = S.p & C_FLAG;
    S.p = (uint8_t)((S.p & ~C_FLAG) | (v >> 7));
    v = (uint8_t)((v << 1) | c);
    set_zn(v);
    return v;
}
static uint8_t do_ror(uint8_t v)
{
    uint8_t c = S.p & C_FLAG;
    S.p = (uint8_t)((S.p & ~C_FLAG) | (v & 1));
    v = (uint8_t)((v >> 1) | (c << 7));
    set_zn(v);
    return v;
}

/* NMI / IRQ / BRK: 7 cycles. An NMI that arrives before the vector fetch hijacks IRQ and BRK. */
static void cpu_interrupt(int brk)
{
    if (brk) { rd(S.pc); S.pc++; }
    else { rd(S.pc); rd(S.pc); }
    push((uint8_t)(S.pc >> 8)); push((uint8_t)S.pc);
    push((uint8_t)((S.p & ~B_FLAG) | U_FLAG | (brk ? B_FLAG : 0)));
    uint16_t vec = 0xFFFE;
    if (S.need_nmi) { S.need_nmi = 0; vec = 0xFFFA; }
    S.p |= I_FLAG;
    uint16_t lo = rd(vec), hi = rd((uint16_t)(vec + 1));
    S.pc = (uint16_t)(lo | (hi << 8));
    S.int_skip = 1;                       /* the first handler instruction always runs before the next interrupt */
}

static void cpu_step(void)
{
    if (S.int_skip) S.int_skip = 0;
    else if (S.need_nmi || S.run_irq) { cpu_interrupt(0); return; }
    uint8_t op = rd(S.pc++), m;
    int aaa = op >> 5, bbb = (op >> 2) & 7, cc = op & 3;
    int mode;
    uint16_t ea, lo, hi;

    if (cc == 1) {
        static const uint8_t md[8] = {M_IZX, M_ZP, M_IMM, M_ABS, M_IZY, M_ZPX, M_ABY, M_ABX};
        mode = md[bbb];
        if (aaa == 4) {
            if (mode == M_IMM) { rd(S.pc++); return; }
            ea = get_ea(mode, 1); wr(ea, S.a); return;
        }
        ea = get_ea(mode, 0);
        m = rd(ea);
        switch (aaa) {
        case 0: S.a |= m; set_zn(S.a); break;
        case 1: S.a &= m; set_zn(S.a); break;
        case 2: S.a ^= m; set_zn(S.a); break;
        case 3: do_adc(m); break;
        case 5: S.a = m; set_zn(m); break;
        case 6: do_cmp(S.a, m); break;
        case 7: do_adc((uint8_t)~m); break;
        }
    } else if (cc == 2) {
        if (bbb == 2) {
            rd(S.pc);
            switch (aaa) {
            case 0: S.a = do_asl(S.a); break;
            case 1: S.a = do_rol(S.a); break;
            case 2: S.a = do_lsr(S.a); break;
            case 3: S.a = do_ror(S.a); break;
            case 4: S.a = S.x; set_zn(S.a); break;
            case 5: S.x = S.a; set_zn(S.x); break;
            case 6: S.x--; set_zn(S.x); break;
            default: break;
            }
        } else if (bbb == 0) {
            m = rd(S.pc++);
            if (aaa == 5) { S.x = m; set_zn(m); }
        } else if (bbb == 4) {
            rd(S.pc);
        } else if (bbb == 6) {
            rd(S.pc);
            if (aaa == 4) S.sp = S.x;
            else if (aaa == 5) { S.x = S.sp; set_zn(S.x); }
        } else if (aaa == 4 && bbb == 7) {
            sh_store(M_ABY, S.x);                                   /* SHX abs,Y */
        } else {
            mode = bbb == 1 ? M_ZP : bbb == 3 ? M_ABS : bbb == 5 ? ((aaa == 4 || aaa == 5) ? M_ZPY : M_ZPX)
                                                                 : (aaa == 5 ? M_ABY : M_ABX);
            if (aaa == 4) { ea = get_ea(mode, 1); wr(ea, S.x); }
            else if (aaa == 5) { ea = get_ea(mode, 0); S.x = rd(ea); set_zn(S.x); }
            else {
                ea = get_ea(mode, 1);
                m = rd(ea);
                wr(ea, m);                                           /* RMW dummy write of the old value */
                switch (aaa) {
                case 0: m = do_asl(m); break;
                case 1: m = do_rol(m); break;
                case 2: m = do_lsr(m); break;
                case 3: m = do_ror(m); break;
                case 6: m--; set_zn(m); break;
                case 7: m++; set_zn(m); break;
                }
                wr(ea, m);
            }
        }
    } else if (cc == 0) {
        if (bbb == 4) {
            static const uint8_t flag[4] = {N_FLAG, V_FLAG, C_FLAG, Z_FLAG};
            int8_t off = (int8_t)rd(S.pc++);
            int want = aaa & 1, f = (S.p & flag[aaa >> 1]) != 0;
            if (f == want) {
                uint16_t np = (uint16_t)(S.pc + off);
                int cross = (np ^ S.pc) & 0xFF00;
                if (!cross) S.br_quirk = 1;                          /* a taken branch without page cross polls IRQ one cycle early */
                rd(S.pc);
                if (cross) rd((uint16_t)((S.pc & 0xFF00) | (np & 0xFF)));
                S.pc = np;
            }
        } else if (bbb == 0 && aaa < 4) {
            switch (aaa) {
            case 0:
                cpu_interrupt(1);
                break;
            case 1:
                lo = rd(S.pc++);
                rd((uint16_t)(0x100 | S.sp));
                push((uint8_t)(S.pc >> 8)); push((uint8_t)S.pc);
                hi = rd(S.pc);
                S.pc = (uint16_t)(lo | (hi << 8));
                break;
            case 2:
                rd(S.pc);
                rd((uint16_t)(0x100 | S.sp));
                S.p = (uint8_t)((pull() & ~B_FLAG) | U_FLAG);
                lo = pull(); hi = pull();
                S.pc = (uint16_t)(lo | (hi << 8));
                break;
            default:
                rd(S.pc);
                rd((uint16_t)(0x100 | S.sp));
                lo = pull(); hi = pull();
                S.pc = (uint16_t)(lo | (hi << 8));
                rd(S.pc);
                S.pc++;
                break;
            }
        } else if (bbb == 2) {
            rd(S.pc);
            switch (aaa) {
            case 0: push(S.p | B_FLAG | U_FLAG); break;
            case 1: rd((uint16_t)(0x100 | S.sp)); S.p = (uint8_t)((pull() & ~B_FLAG) | U_FLAG); break;
            case 2: push(S.a); break;
            case 3: rd((uint16_t)(0x100 | S.sp)); S.a = pull(); set_zn(S.a); break;
            case 4: S.y--; set_zn(S.y); break;
            case 5: S.y = S.a; set_zn(S.y); break;
            case 6: S.y++; set_zn(S.y); break;
            case 7: S.x++; set_zn(S.x); break;
            }
        } else if (bbb == 6) {
            rd(S.pc);
            switch (aaa) {
            case 0: S.p &= ~C_FLAG; break;
            case 1: S.p |= C_FLAG; break;
            case 2: S.p &= ~I_FLAG; break;
            case 3: S.p |= I_FLAG; break;
            case 4: S.a = S.y; set_zn(S.a); break;
            case 5: S.p &= ~V_FLAG; break;
            case 6: S.p &= ~D_FLAG; break;
            case 7: S.p |= D_FLAG; break;
            }
        } else if (bbb == 3 && aaa == 2) {
            lo = rd(S.pc++); hi = rd(S.pc);
            S.pc = (uint16_t)(lo | (hi << 8));
        } else if (bbb == 3 && aaa == 3) {
            lo = rd(S.pc++); hi = rd(S.pc++);
            uint16_t ptr = (uint16_t)(lo | (hi << 8));
            lo = rd(ptr); hi = rd((uint16_t)((ptr & 0xFF00) | ((ptr + 1) & 0xFF)));
            S.pc = (uint16_t)(lo | (hi << 8));
        } else if (aaa == 4 && bbb == 7) {
            sh_store(M_ABX, S.y);                                    /* SHY abs,X */
        } else {
            mode = bbb == 0 ? M_IMM : bbb == 1 ? M_ZP : bbb == 3 ? M_ABS : bbb == 5 ? M_ZPX : M_ABX;
            if (aaa == 4) {
                if (bbb == 0) { rd(S.pc++); }
                else { ea = get_ea(mode, 1); wr(ea, S.y); }
            } else {
                ea = get_ea(mode, 0);
                m = rd(ea);
                int plain = (bbb == 0 || bbb == 1 || bbb == 3);
                switch (aaa) {
                case 1: if (bbb == 1 || bbb == 3) {
                            S.p = (uint8_t)((S.p & ~(Z_FLAG | V_FLAG | N_FLAG)) | ((S.a & m) ? 0 : Z_FLAG) | (m & 0xC0));
                        } break;
                case 5: S.y = m; set_zn(m); break;
                case 6: if (plain) do_cmp(S.y, m); break;
                case 7: if (plain) do_cmp(S.x, m); break;
                default: break;
                }
            }
        }
    } else { /* cc == 3: unofficial opcodes */
        static const uint8_t md[8] = {M_IZX, M_ZP, M_IMM, M_ABS, M_IZY, M_ZPX, M_ABY, M_ABX};
        mode = md[bbb];
        if (bbb == 2) {
            m = rd(S.pc++);
            switch (op) {
            case 0xEB: do_adc((uint8_t)~m); break;
            case 0x0B: case 0x2B: S.a &= m; set_zn(S.a); S.p = (uint8_t)((S.p & ~C_FLAG) | (S.a >> 7)); break;
            case 0x4B: S.a &= m; S.a = do_lsr(S.a); break;
            case 0x6B: {                                             /* ARR */
                S.a &= m;
                uint8_t c = S.p & C_FLAG;
                S.a = (uint8_t)((S.a >> 1) | (c << 7));
                set_zn(S.a);
                S.p &= ~(C_FLAG | V_FLAG);
                if (S.a & 0x40) S.p |= C_FLAG;
                if (((S.a >> 6) ^ (S.a >> 5)) & 1) S.p |= V_FLAG;
            } break;
            case 0x8B: S.a = (uint8_t)(S.x & m); set_zn(S.a); break;        /* ANE, magic $FF */
            case 0xAB: S.a = S.x = m; set_zn(m); break;                      /* LXA, magic $FF */
            case 0xCB: { unsigned t = (S.a & S.x) - m; S.p = (uint8_t)((S.p & ~C_FLAG) | ((S.a & S.x) >= m ? C_FLAG : 0)); S.x = (uint8_t)t; set_zn(S.x); } break;
            default: break;
            }
        } else if (aaa == 4) {
            if (bbb == 4) sh_store(M_IZY, (uint8_t)(S.a & S.x));              /* SHA (zp),Y */
            else if (bbb == 6) { S.sp = (uint8_t)(S.a & S.x); sh_store(M_ABY, S.sp); }   /* TAS / SHS */
            else if (bbb == 7) sh_store(M_ABY, (uint8_t)(S.a & S.x));         /* SHA abs,Y */
            else {
                if (bbb == 5) mode = M_ZPY;
                ea = get_ea(mode, 1); wr(ea, S.a & S.x);
            }
        } else if (aaa == 5) {
            if (bbb == 5) mode = M_ZPY;
            if (bbb == 7) mode = M_ABY;
            ea = get_ea(mode, 0);
            m = rd(ea);
            if (bbb == 6) { m &= S.sp; S.sp = m; }                             /* LAS / LAE */
            S.a = S.x = m;
            set_zn(m);
        } else {
            ea = get_ea(mode, 1);
            m = rd(ea);
            wr(ea, m);
            switch (aaa) {
            case 0: m = do_asl(m); S.a |= m; set_zn(S.a); break;
            case 1: m = do_rol(m); S.a &= m; set_zn(S.a); break;
            case 2: m = do_lsr(m); S.a ^= m; set_zn(S.a); break;
            case 3: m = do_ror(m); do_adc(m); break;
            case 6: m--; do_cmp(S.a, m); break;
            case 7: m++; do_adc((uint8_t)~m); break;
            }
            wr(ea, m);
        }
    }
}

static void console_power(void)
{
    memset(&S, 0, sizeof S);
    apu_reset();
    mapper_power();
    if (mapper_desk) desk_power();
    S.sp = 0xFD;
    S.p = 0x24;
    S.cycles = 7;
    S.pc = (uint16_t)(bus_peek(0xFFFC) | (bus_peek(0xFFFD) << 8));
    frame_ready = 0;
}

static void run_one_frame(void);

/* ------------------------------------------------------------------ */
/* Keyboard bindings (X11 keysyms as sent by VNC clients)               */
/* ------------------------------------------------------------------ */
typedef struct { uint32_t ks; uint8_t player, mask, down; uint64_t hold_until; } Bind;
static Bind binds[256];
static int nbinds;

static const struct { const char *n; uint8_t m; } btn_names[] = {
    {"a", BTN_A}, {"b", BTN_B}, {"select", BTN_SELECT}, {"start", BTN_START},
    {"up", BTN_UP}, {"down", BTN_DOWN}, {"left", BTN_LEFT}, {"right", BTN_RIGHT},
};
#define NBTN 8

static const struct { const char *n; uint32_t k; } key_names[] = {
    {"up", 0xff52}, {"down", 0xff54}, {"left", 0xff51}, {"right", 0xff53},
    {"return", 0xff0d}, {"enter", 0xff0d}, {"space", 0x20}, {"tab", 0xff09},
    {"backspace", 0xff08}, {"escape", 0xff1b}, {"esc", 0xff1b}, {"delete", 0xffff},
    {"insert", 0xff63}, {"home", 0xff50}, {"end", 0xff57}, {"pgup", 0xff55}, {"pgdn", 0xff56},
    {"shift_l", 0xffe1}, {"shift_r", 0xffe2}, {"ctrl_l", 0xffe3}, {"ctrl_r", 0xffe4},
    {"alt_l", 0xffe9}, {"alt_r", 0xffea}, {"pause", 0xff13},
    {"kp_enter", 0xff8d}, {"kp_0", 0xffb0}, {"kp_1", 0xffb1}, {"kp_2", 0xffb2}, {"kp_3", 0xffb3},
    {"kp_4", 0xffb4}, {"kp_5", 0xffb5}, {"kp_6", 0xffb6}, {"kp_7", 0xffb7}, {"kp_8", 0xffb8},
    {"kp_9", 0xffb9}, {"kp_up", 0xff97}, {"kp_down", 0xff99}, {"kp_left", 0xff96},
    {"kp_right", 0xff98}, {"kp_begin", 0xff9d}, {"kp_end", 0xff9c}, {"kp_insert", 0xff9e},
    {"comma", ','}, {"period", '.'}, {"slash", '/'}, {"semicolon", ';'}, {"apostrophe", '\''},
};

static int parse_keyname(const char *s, uint32_t *out)
{
    for (size_t i = 0; i < sizeof key_names / sizeof *key_names; i++)
        if (!strcasecmp(s, key_names[i].n)) { *out = key_names[i].k; return 0; }
    if (strlen(s) >= 2 && (s[0] == 'f' || s[0] == 'F') && isdigit((unsigned char)s[1])) {
        int n = atoi(s + 1);
        if (n >= 1 && n <= 12) { *out = 0xffbe + (uint32_t)(n - 1); return 0; }
    }
    if (strlen(s) == 1) { *out = (uint32_t)tolower((unsigned char)s[0]); return 0; }
    return -1;
}

static const char *keyname_of(uint32_t ks)
{
    static char buf[16];
    for (size_t i = 0; i < sizeof key_names / sizeof *key_names; i++)
        if (key_names[i].k == ks) return key_names[i].n;
    if (ks >= 0xffbe && ks <= 0xffc9) { snprintf(buf, sizeof buf, "f%u", ks - 0xffbe + 1); return buf; }
    if (ks > 0x20 && ks < 0x7f) { snprintf(buf, sizeof buf, "%c", (int)ks); return buf; }
    snprintf(buf, sizeof buf, "0x%x", ks);
    return buf;
}

static void bind_add(int player, uint8_t mask, uint32_t ks)
{
    if (nbinds >= (int)(sizeof binds / sizeof *binds)) return;
    binds[nbinds].ks = ks; binds[nbinds].player = (uint8_t)player;
    binds[nbinds].mask = mask; binds[nbinds].down = 0; binds[nbinds].hold_until = 0;
    nbinds++;
}
static void bind_clear(int player, uint8_t mask)
{
    int j = 0;
    for (int i = 0; i < nbinds; i++)
        if (!(binds[i].player == player && binds[i].mask == mask)) binds[j++] = binds[i];
    nbinds = j;
}

static void default_binds(void)
{
    /* Player 1: arrows or WASD, Z/J = B (run/fire), X/K/Space = A (jump) */
    static const struct { uint8_t m; uint32_t k[4]; } p1[] = {
        {BTN_UP, {0xff52, 'w', 0, 0}}, {BTN_DOWN, {0xff54, 's', 0, 0}},
        {BTN_LEFT, {0xff51, 'a', 0, 0}}, {BTN_RIGHT, {0xff53, 'd', 0, 0}},
        {BTN_A, {'x', 'k', ' ', 0}}, {BTN_B, {'z', 'j', 0, 0}},
        {BTN_START, {0xff0d, 'e', 0, 0}}, {BTN_SELECT, {0xffe2, 0xff08, 'q', 0}},
    };
    /* Player 2: numpad (NumLock on or off) */
    static const struct { uint8_t m; uint32_t k[4]; } p2[] = {
        {BTN_UP, {0xffb8, 0xff97, 0, 0}}, {BTN_DOWN, {0xffb5, 0xff9d, 0, 0}},
        {BTN_LEFT, {0xffb4, 0xff96, 0, 0}}, {BTN_RIGHT, {0xffb6, 0xff98, 0, 0}},
        {BTN_A, {0xffb2, 0xff99, 0, 0}}, {BTN_B, {0xffb1, 0xff9c, 0, 0}},
        {BTN_START, {0xff8d, 0, 0, 0}}, {BTN_SELECT, {0xffb0, 0xff9e, 0, 0}},
    };
    nbinds = 0;
    for (size_t i = 0; i < sizeof p1 / sizeof *p1; i++)
        for (int j = 0; j < 4 && p1[i].k[j]; j++) bind_add(0, p1[i].m, p1[i].k[j]);
    for (size_t i = 0; i < sizeof p2 / sizeof *p2; i++)
        for (int j = 0; j < 4 && p2[i].k[j]; j++) bind_add(1, p2[i].m, p2[i].k[j]);
}

/* -keymap p1.a=x:k:space,p2.b=kp_1 */
static void apply_keymap(const char *spec)
{
    char *cp = strdup(spec), *save = NULL;
    for (char *item = strtok_r(cp, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(item, '=');
        if (!eq) die("-keymap: expected player.button=key[:key...], got '%s'", item);
        *eq = 0;
        char *val = eq + 1, *dot = strchr(item, '.');
        int player = 0;
        const char *bn = item;
        if (dot) {
            *dot = 0;
            if (!strcasecmp(item, "p1")) player = 0;
            else if (!strcasecmp(item, "p2")) player = 1;
            else die("-keymap: unknown player '%s' (use p1 or p2)", item);
            bn = dot + 1;
        }
        int mask = 0;
        for (int i = 0; i < NBTN; i++) if (!strcasecmp(bn, btn_names[i].n)) mask = btn_names[i].m;
        if (!mask) die("-keymap: unknown button '%s'", bn);
        bind_clear(player, (uint8_t)mask);
        char *s2 = NULL;
        for (char *k = strtok_r(val, ":", &s2); k; k = strtok_r(NULL, ":", &s2)) {
            uint32_t ks;
            if (parse_keyname(k, &ks)) die("-keymap: unknown key '%s'", k);
            bind_add(player, (uint8_t)mask, ks);
        }
    }
    free(cp);
}

/* Touch keyboards (bVNC on Android etc.) send press+release back to back, often
 * within one video frame, so the game would never see the button. Every press is
 * therefore kept for at least key_hold emulated frames (-keyhold N, default 3). */
static int key_hold = 3;

static void recompute_pad_host(void)
{
    pad_host[0] = pad_host[1] = 0;
    for (int i = 0; i < nbinds; i++)
        if (binds[i].down || host_frames < binds[i].hold_until) pad_host[binds[i].player] |= binds[i].mask;
}

static void release_all_keys(void)
{
    for (int i = 0; i < nbinds; i++) binds[i].down = 0, binds[i].hold_until = 0;
    recompute_pad_host();
}

enum { HK_SAVE, HK_LOAD, HK_PAUSE };
static void hotkey(int which);

static void handle_key(uint32_t ks, int down)
{
    if (mapper_desk && machine == MACH_NES && nd_id[ND_KBD][0]) { adp_key(ks, down); return; }
    if ((ks & 0xff000000u) == 0x01000000u) ks &= 0x00ffffffu; /* Unicode keysyms from Android IMEs */
    if (ks >= 'A' && ks <= 'Z') ks += 32;
    if (down) {
        if (ks == 0xffc2) { hotkey(HK_SAVE); return; }                 /* F5 */
        if (ks == 0xffc4) { hotkey(HK_LOAD); return; }                 /* F7 */
        if (ks == 0xffc5 || ks == 0xff13) { hotkey(HK_PAUSE); return; } /* F8 / Pause */
    }
    for (int i = 0; i < nbinds; i++)
        if (binds[i].ks == ks) {
            if (down && !binds[i].down) binds[i].hold_until = host_frames + (uint64_t)key_hold;
            binds[i].down = (uint8_t)down;
        }
    recompute_pad_host();
}

/* monitor "sendkey": timed presses counted in emulated frames */
typedef struct { uint8_t player, mask, active; uint64_t until; } Hold;
static Hold holds[64];

static void holds_recompute(void)
{
    pad_mon[0] = pad_mon[1] = 0;
    for (int i = 0; i < 64; i++)
        if (holds[i].active) pad_mon[holds[i].player] |= holds[i].mask;
}
static void holds_tick(void)
{
    int ch = 0;
    for (int i = 0; i < 64; i++)
        if (holds[i].active && cur_frame() >= holds[i].until) { holds[i].active = 0; ch = 1; }
    if (ch) holds_recompute();
}
static void holds_clear(void)
{
    memset(holds, 0, sizeof holds);
    holds_recompute();
}
static int hold_add(int player, uint8_t mask, uint64_t frames)
{
    for (int i = 0; i < 64; i++)
        if (!holds[i].active) {
            holds[i].active = 1; holds[i].player = (uint8_t)player; holds[i].mask = mask;
            holds[i].until = cur_frame() + frames;
            holds_recompute();
            return 0;
        }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Devices (-device / device_add / device_del / info qtree)             */
/* ------------------------------------------------------------------ */
#define ZAPPER_DRIVER "zapper-light-gun"

static Zapper *zapper_find(const char *id)
{
    for (int i = 0; i < 2; i++)
        if (zapper[i].present && !strcmp(zapper[i].id, id)) return &zapper[i];
    return NULL;
}

static int nd_find_driver(const char *d) { for (int i = 0; i < ND_N; i++) if (!strcmp(d, nd_driver[i])) return i; return -1; }
static int device_known(const char *driver) { return !strcmp(driver, ZAPPER_DRIVER) || nd_find_driver(driver) >= 0; }

/* "driver[,id=..][,drive=..][,file=..]" */
static int nespc_device_add(const char *spec, char *err, size_t en)
{
    char buf[1200], *save = NULL, *id = NULL, *drive = NULL, *file = NULL;
    snprintf(buf, sizeof buf, "%s", spec);
    int k = nd_find_driver(strtok_r(buf, ",", &save));
    for (char *tok; (tok = strtok_r(NULL, ",", &save)); ) {
        if (!strncmp(tok, "id=", 3)) id = tok + 3;
        else if (!strncmp(tok, "drive=", 6) && k == ND_SD) drive = tok + 6;
        else if (!strncmp(tok, "file=", 5) && k == ND_MIDI) file = tok + 5;
        else { snprintf(err, en, "Property '%s.%s' not found", nd_driver[k], tok); return -1; }
    }
    if (nd_id[k][0]) { snprintf(err, en, "'%s' is already plugged in", nd_driver[k]); return -1; }
    if (k == ND_SD) {
        int i = 0;
        while (drive && i < ndrives && strcmp(drives[i].id, drive)) i++;
        if (!drive || i == ndrives) { snprintf(err, en, "sd-card needs drive=<id> of a -drive if=none,id=<id>,file=..."); return -1; }
        if (sd_root[0]) { snprintf(err, en, "an SD card is already inserted"); return -1; }
        sd_attach(drives[i].file, drives[i].ro);
    }
    if (file) midi_open(file);
    snprintf(nd_id[k], sizeof nd_id[k], "%s", id && *id ? id : nd_driver[k]);
    return 0;
}

static const char DEVICE_LIST_HELP[] =
    "Input devices:\n"
    "name \"usb-kbd\", desc \"NESPC keyboard (adapter, port 2)\"\n"
    "name \"usb-mouse\", desc \"NESPC mouse (adapter, port 2)\"\n"
    "name \"usb-midi\", desc \"NESPC MIDI keyboard, file=/dev/snd/midiC1D0\"\n"
    "name \"sd-card\", desc \"NESPC SD card, drive=<id>\"\n"
    "name \"" ZAPPER_DRIVER "\", bus nes-ports, desc \"NES Zapper: VNC pointer aims, left button pulls the trigger\"\n";

static const char DEVICE_PROPS_HELP[] =
    ZAPPER_DRIVER " options:\n"
    "  id=<str>\n"
    "  port=<int32>           controller port 1 or 2 (default: first free, trying 2 then 1;\n"
    "                         the gun replaces the joypad on that port)\n"
    "  radius=<int32>         0..8, pixels around the aim point the sensor sees (default 2)\n"
    "  threshold=<int32>      0..255, brightness needed to count as light (default 170)\n"
    "  persistence=<int32>    1..262, scanlines the sensor stays lit after the beam passed (default 26)\n"
    "  release-ms=<int32>     0..5000, trigger springs back after this long, 0 = never (default 100)\n";

static int dev_int(const char *name, const char *val, long lo, long hi, int *out, char *err, size_t en)
{
    char *end;
    long v = strtol(val, &end, 0);
    if (end == val || *end || v < lo || v > hi) {
        snprintf(err, en, "Parameter '%s' expects a number between %ld and %ld", name, lo, hi);
        return -1;
    }
    *out = (int)v;
    return 0;
}

/* spec: "zapper-light-gun[,prop=value...]". 0 = added, 1 = help was printed, -1 = error in err. */
static int device_add(const char *spec, char *err, size_t en)
{
    char buf[512];
    snprintf(buf, sizeof buf, "%s", spec);
    char *save = NULL, *drv = strtok_r(buf, ",", &save);
    if (!drv) { snprintf(err, en, "Parameter 'driver' is missing"); return -1; }
    if (!device_known(drv)) { snprintf(err, en, "'%s' is not a valid device model name", drv); return -1; }
    if (nd_find_driver(drv) >= 0) return nespc_device_add(spec, err, en);
    if (machine != MACH_NES) { snprintf(err, en, "device '%s' is a NES peripheral and cannot be plugged into the %s", drv, machine == MACH_GBA ? "Game Boy Advance" : "Game Boy"); return -1; }

    Zapper z;
    memset(&z, 0, sizeof z);
    z.radius = 2; z.threshold = 170; z.persistence = 26; z.release_ms = 100;
    z.x = z.y = -1;
    int port = 0, want_help = 0;
    for (char *tok = strtok_r(NULL, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) {
            if (!strcmp(tok, "help") || !strcmp(tok, "?")) { want_help = 1; continue; }
            snprintf(err, en, "Property '%s.%s' needs a value (%s=<value>)", drv, tok, tok);
            return -1;
        }
        *eq++ = 0;
        if (!strcmp(tok, "id")) {
            if (!*eq || strlen(eq) >= sizeof z.id || !isalpha((unsigned char)*eq)) {
                snprintf(err, en, "Parameter 'id' expects an identifier starting with a letter (max %zu chars)", sizeof z.id - 1);
                return -1;
            }
            for (const char *c = eq; *c; c++)
                if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-' && *c != '.') {
                    snprintf(err, en, "Parameter 'id' may only contain letters, digits, '_', '-' and '.'");
                    return -1;
                }
            snprintf(z.id, sizeof z.id, "%s", eq);
        }
        else if (!strcmp(tok, "port")) { if (dev_int(tok, eq, 1, 2, &port, err, en)) return -1; }
        else if (!strcmp(tok, "radius")) { if (dev_int(tok, eq, 0, 8, &z.radius, err, en)) return -1; }
        else if (!strcmp(tok, "threshold")) { if (dev_int(tok, eq, 0, 255, &z.threshold, err, en)) return -1; }
        else if (!strcmp(tok, "persistence")) { if (dev_int(tok, eq, 1, 262, &z.persistence, err, en)) return -1; }
        else if (!strcmp(tok, "release-ms")) { if (dev_int(tok, eq, 0, 5000, &z.release_ms, err, en)) return -1; }
        else { snprintf(err, en, "Property '%s.%s' not found", drv, tok); return -1; }
    }
    if (want_help) return 1;

    if (z.id[0] && zapper_find(z.id)) { snprintf(err, en, "Duplicate device ID '%s'", z.id); return -1; }
    if (port) {
        if (zapper[port - 1].present) {
            snprintf(err, en, "Bus 'nes-ports': port %d is already used by '%s'", port, zapper[port - 1].id);
            return -1;
        }
    } else {
        port = !zapper[1].present ? 2 : !zapper[0].present ? 1 : 0;
        if (!port) { snprintf(err, en, "Bus 'nes-ports': no free controller port"); return -1; }
    }
    if (!z.id[0])
        for (int n = 0;; n++) {
            snprintf(z.id, sizeof z.id, "zapper%d", n);
            if (!zapper_find(z.id)) break;
        }
    z.port = port;
    z.present = 1;
    zapper_init_luma();
    zapper[port - 1] = z;
    return 0;
}

static int device_del(const char *id, char *err, size_t en)
{
    for (int k = 0; k < ND_N; k++)
        if (nd_id[k][0] && !strcmp(nd_id[k], id)) {
            if (k == ND_SD) { sd_close(); sd_root[0] = 0; }
            if (k == ND_MIDI && midi_fd >= 0) { close(midi_fd); midi_fd = -1; }
            nd_id[k][0] = 0;
            return 0;
        }
    Zapper *z = zapper_find(id);
    if (!z) { snprintf(err, en, "Device '%s' not found", id); return -1; }
    memset(z, 0, sizeof *z);
    return 0;
}

static const char *zapper_aim_str(const Zapper *z, char *buf, size_t n)
{
    if (z->x < 0) snprintf(buf, n, "off-screen");
    else snprintf(buf, n, "%d,%d", z->x, z->y);
    return buf;
}

static void zapper_reset_state(void)
{
    for (int i = 0; i < 2; i++) { zapper[i].mon_until = 0; zapper[i].hold_until = 0; zapper[i].btn = 0; }
}

/* ------------------------------------------------------------------ */
/* Snapshots (savevm / loadvm / delvm / info snapshots)                 */
/* ------------------------------------------------------------------ */
typedef struct {
    char magic[8];
    uint32_t version, rom_crc, state_size, id, reserved;
    uint64_t created, frame;
    char tag[64];
} SnapHdr;
typedef struct { SnapHdr h; long fsize; } SnapInfo;

static char snapdir[700];
static int snap_is_tmp;

static int valid_tag(const char *t)
{
    size_t n = strlen(t);
    if (!n || n > 63 || t[0] == '.') return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)t[i]) && t[i] != '_' && t[i] != '-' && t[i] != '.') return 0;
    return 1;
}

static int snapinfo_cmp(const void *a, const void *b)
{
    const SnapInfo *x = a, *y = b;
    return (x->h.id > y->h.id) - (x->h.id < y->h.id);
}

static int snap_list(SnapInfo **out)
{
    int cap = 16, n = 0;
    SnapInfo *a = malloc((size_t)cap * sizeof *a);
    DIR *d = opendir(snapdir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l < 5 || strcmp(e->d_name + l - 4, ".vsv")) continue;
            char p[1000];
            snprintf(p, sizeof p, "%s/%s", snapdir, e->d_name);
            FILE *f = fopen(p, "rb");
            if (!f) continue;
            SnapHdr h;
            if (fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, "VNESSNAP", 8)) { fclose(f); continue; }
            fseek(f, 0, SEEK_END);
            long fs = ftell(f);
            fclose(f);
            if (n == cap) { cap *= 2; a = realloc(a, (size_t)cap * sizeof *a); }
            a[n].h = h; a[n].fsize = fs; n++;
        }
        closedir(d);
    }
    qsort(a, (size_t)n, sizeof *a, snapinfo_cmp);
    *out = a;
    return n;
}

static int snap_find(SnapInfo *a, int n, const char *key)
{
    for (int i = 0; i < n; i++) if (!strcmp(a[i].h.tag, key)) return i;
    char *end;
    unsigned long id = strtoul(key, &end, 10);
    if (*key && !*end)
        for (int i = 0; i < n; i++) if (a[i].h.id == id) return i;
    return -1;
}

static int do_savevm(const char *tag, char *err, size_t en)
{
    if (mapper_desk) { snprintf(err, en, "snapshots are not supported for NESPC yet"); return -1; }
    char auto_tag[64];
    if (!tag || !*tag) {
        time_t t = time(NULL);
        struct tm tmv;
        localtime_r(&t, &tmv);
        strftime(auto_tag, sizeof auto_tag, "vm-%Y%m%d%H%M%S", &tmv);
        tag = auto_tag;
    }
    if (!valid_tag(tag)) { snprintf(err, en, "invalid snapshot name '%s' (use letters, digits, . _ -)", tag); return -1; }
    SnapInfo *a;
    int n = snap_list(&a);
    uint32_t id = 1;
    int existing = -1;
    for (int i = 0; i < n; i++) {
        if (a[i].h.id >= id) id = a[i].h.id + 1;
        if (!strcmp(a[i].h.tag, tag)) existing = i;
    }
    if (existing >= 0) id = a[existing].h.id;
    free(a);
    SnapHdr h;
    memset(&h, 0, sizeof h);
    memcpy(h.magic, "VNESSNAP", 8);
    const void *state = machine == MACH_GBA ? (const void *)&GA : machine == MACH_GB ? (const void *)&G : (const void *)&S;
    size_t state_size = machine == MACH_GBA ? sizeof GA : machine == MACH_GB ? sizeof G : sizeof S;
    h.version = machine == MACH_GBA ? 5 : machine == MACH_GB ? 3 : (nes_pal ? 4 : 2); h.rom_crc = rom_crc; h.state_size = (uint32_t)state_size; h.id = id;
    h.created = (uint64_t)time(NULL); h.frame = cur_frame();
    snprintf(h.tag, sizeof h.tag, "%s", tag);
    char path[1000], tmp[1010];
    snprintf(path, sizeof path, "%s/%s.vsv", snapdir, tag);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { snprintf(err, en, "cannot write '%s': %s", tmp, strerror(errno)); return -1; }
    int ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(state, state_size, 1, f) == 1;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, path)) { unlink(tmp); snprintf(err, en, "write error on snapshot '%s'", tag); return -1; }
    return 0;
}

static int do_loadvm(const char *key, char *err, size_t en)
{
    if (mapper_desk) { snprintf(err, en, "snapshots are not supported for NESPC yet"); return -1; }
    SnapInfo *a;
    int n = snap_list(&a);
    int i = snap_find(a, n, key);
    if (i < 0) { free(a); snprintf(err, en, "snapshot '%s' not found", key); return -1; }
    SnapHdr h = a[i].h;
    free(a);
    size_t state_size = machine == MACH_GBA ? sizeof GA : machine == MACH_GB ? sizeof G : sizeof S;
    if (h.version != (machine == MACH_GBA ? 5 : machine == MACH_GB ? 3 : (nes_pal ? 4 : 2)) || h.state_size != state_size) { snprintf(err, en, "snapshot '%s' is from an incompatible VNES build or a different machine/region", key); return -1; }
    if (h.rom_crc != rom_crc) { snprintf(err, en, "snapshot '%s' was taken with a different ROM", key); return -1; }
    char path[1000];
    snprintf(path, sizeof path, "%s/%s.vsv", snapdir, h.tag);
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, en, "cannot open '%s': %s", path, strerror(errno)); return -1; }
    void *c = malloc(state_size);
    SnapHdr h2;
    int ok = fread(&h2, sizeof h2, 1, f) == 1 && fread(c, state_size, 1, f) == 1;
    fclose(f);
    if (!ok) { free(c); snprintf(err, en, "snapshot '%s' is truncated or corrupt", key); return -1; }
    memcpy(machine == MACH_GBA ? (void *)&GA : machine == MACH_GB ? (void *)&G : (void *)&S, c, state_size);
    free(c);
    frame_ready = 0;
    holds_clear();
    return 0;
}

static int do_delvm(const char *key, char *err, size_t en)
{
    SnapInfo *a;
    int n = snap_list(&a);
    int i = snap_find(a, n, key);
    if (i < 0) { free(a); snprintf(err, en, "snapshot '%s' not found", key); return -1; }
    char path[1000];
    snprintf(path, sizeof path, "%s/%s.vsv", snapdir, a[i].h.tag);
    free(a);
    if (unlink(path)) { snprintf(err, en, "cannot delete '%s': %s", path, strerror(errno)); return -1; }
    return 0;
}

static void cleanup_tmp_snapshots(void)
{
    if (!snap_is_tmp) return;
    DIR *d = opendir(snapdir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            char p[1000];
            snprintf(p, sizeof p, "%s/%s", snapdir, e->d_name);
            unlink(p);
        }
        closedir(d);
    }
    rmdir(snapdir);
}

/* ------------------------------------------------------------------ */
/* Screenshots: PNG (stored deflate, no zlib needed) or PPM             */
/* ------------------------------------------------------------------ */
static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
    uint8_t b[4];
    put_be32(b, len);
    fwrite(b, 1, 4, f);
    fwrite(type, 1, 4, f);
    if (len) fwrite(data, 1, len, f);
    uint32_t c = crc32_update(0, type, 4);
    if (len) c = crc32_update(c, data, len);
    put_be32(b, c);
    fwrite(b, 1, 4, f);
}

static int write_screenshot(const char *path)
{
    const int FW = g_fbw, FH = g_fbh;
    uint8_t *rgb = malloc((size_t)FW * FH * 3);
    for (int i = 0; i < FW * FH; i++) {
        uint32_t c = cur_fb32 ? cur_fb32[i] : cur_pal[cur_fb[i] & 63];
        rgb[i * 3] = (uint8_t)(c >> 16); rgb[i * 3 + 1] = (uint8_t)(c >> 8); rgb[i * 3 + 2] = (uint8_t)c;
    }
    FILE *f = fopen(path, "wb");
    if (!f) { free(rgb); return -1; }
    const char *ext = strrchr(path, '.');
    if (ext && !strcasecmp(ext, ".ppm")) {
        fprintf(f, "P6\n%d %d\n255\n", FW, FH);
        fwrite(rgb, 1, (size_t)FW * FH * 3, f);
    } else {
        size_t rowlen = 1 + (size_t)FW * 3, rawlen = rowlen * (size_t)FH;
        uint8_t *raw = malloc(rawlen);
        for (int y = 0; y < FH; y++) {
            raw[y * rowlen] = 0;
            memcpy(raw + y * rowlen + 1, rgb + (size_t)y * FW * 3, (size_t)FW * 3);
        }
        size_t nblk = (rawlen + 65534) / 65535;
        size_t zlen = 2 + rawlen + nblk * 5 + 4;
        uint8_t *z = malloc(zlen);
        size_t o = 0;
        z[o++] = 0x78; z[o++] = 0x01;
        size_t pos = 0;
        uint32_t s1 = 1, s2 = 0;
        for (size_t i = 0; i < rawlen; i++) { s1 = (s1 + raw[i]) % 65521; s2 = (s2 + s1) % 65521; }
        while (pos < rawlen) {
            size_t n = rawlen - pos > 65535 ? 65535 : rawlen - pos;
            z[o++] = (pos + n >= rawlen) ? 1 : 0;
            z[o++] = (uint8_t)(n & 0xFF); z[o++] = (uint8_t)(n >> 8);
            z[o++] = (uint8_t)(~n & 0xFF); z[o++] = (uint8_t)((~n >> 8) & 0xFF);
            memcpy(z + o, raw + pos, n);
            o += n; pos += n;
        }
        put_be32(z + o, (s2 << 16) | s1);
        o += 4;
        static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        fwrite(sig, 1, 8, f);
        uint8_t ihdr[13];
        put_be32(ihdr, (uint32_t)FW); put_be32(ihdr + 4, (uint32_t)FH);
        ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
        png_chunk(f, "IHDR", ihdr, 13);
        png_chunk(f, "IDAT", z, (uint32_t)o);
        png_chunk(f, "IEND", NULL, 0);
        free(raw); free(z);
    }
    int ok = fclose(f) == 0;
    free(rgb);
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* VNC (RFB 3.3 / 3.7 / 3.8, security "None", Raw encoding)             */
/* ------------------------------------------------------------------ */
static unsigned g_pal_gen;                    /* bumped when the Game Boy Color palette changes (VNC rebuilds its colour table) */
static int g_scale = 2;
static char g_name[128] = "VNES";
static int vnc_fd = -1;
static char vnc_addr[80];

typedef struct VncClient {
    int fd, state, ver;
    size_t skip;
    uint8_t *in; size_t inlen, incap;
    uint8_t *out; size_t outlen, outoff, outcap;
    int bpp, be, rs, gs, bs;
    uint32_t rm, gm, bm;
    uint32_t lut[64];
    int req_pending, req_full, have_prev;
    unsigned pal_gen;
    uint8_t prev[240 * 160 * 4];
    char peer[64];
} VncClient;

#define MAX_VC 16
static VncClient *vcs[MAX_VC];

static void put_be16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static unsigned get_be16(const uint8_t *p) { return (unsigned)(p[0] << 8 | p[1]); }
static uint32_t get_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static uint8_t *vc_reserve(VncClient *c, size_t n)
{
    if (c->outoff == c->outlen) c->outoff = c->outlen = 0;
    if (c->outlen + n > c->outcap) {
        c->outcap = (c->outlen + n) * 2;
        c->out = realloc(c->out, c->outcap);
    }
    uint8_t *p = c->out + c->outlen;
    c->outlen += n;
    return p;
}
static void vc_put(VncClient *c, const void *d, size_t n) { memcpy(vc_reserve(c, n), d, n); }

static void vc_build_lut(VncClient *c)
{
    for (int i = 0; i < 64; i++) {
        uint32_t rgb = cur_pal ? cur_pal[i] : 0, r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
        c->lut[i] = ((r * c->rm / 255) << c->rs) | ((g * c->gm / 255) << c->gs) | ((b * c->bm / 255) << c->bs);
    }
}

static void vc_default_format(VncClient *c)
{
    c->bpp = 32; c->be = 0; c->rm = c->gm = c->bm = 255; c->rs = 16; c->gs = 8; c->bs = 0;
    vc_build_lut(c);
}

static void vc_close(VncClient *c)
{
    for (int i = 0; i < MAX_VC; i++) if (vcs[i] == c) vcs[i] = NULL;
    close(c->fd);
    free(c->in); free(c->out); free(c);
    release_all_keys();
    zapper_release_all();
}

static int vc_flush(VncClient *c)
{
    while (c->outoff < c->outlen) {
        ssize_t n = write(c->fd, c->out + c->outoff, c->outlen - c->outoff);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
            return -1;
        }
        c->outoff += (size_t)n;
    }
    c->outoff = c->outlen = 0;
    return 0;
}

static void vc_server_init(VncClient *c)
{
    uint8_t m[24];
    put_be16(m, (unsigned)(g_fbw * g_scale)); put_be16(m + 2, (unsigned)(g_fbh * g_scale));
    m[4] = 32; m[5] = 24; m[6] = 0; m[7] = 1;
    put_be16(m + 8, 255); put_be16(m + 10, 255); put_be16(m + 12, 255);
    m[14] = 16; m[15] = 8; m[16] = 0; m[17] = m[18] = m[19] = 0;
    put_be32(m + 20, (uint32_t)strlen(g_name));
    vc_put(c, m, 24);
    vc_put(c, g_name, strlen(g_name));
}

static void put_px(uint8_t *d, uint32_t v, int bytes, int be)
{
    if (be) for (int i = 0; i < bytes; i++) d[i] = (uint8_t)(v >> (8 * (bytes - 1 - i)));
    else for (int i = 0; i < bytes; i++) d[i] = (uint8_t)(v >> (8 * i));
}

static void vc_try_update(VncClient *c)
{
    if (!c->req_pending || c->state != 3) return;
    if (c->outlen > c->outoff) return; /* previous update still draining */
    const int FW = g_fbw, FH = g_fbh;
    int y0 = 0, y1 = FH - 1, force = 0;
    if (c->pal_gen != g_pal_gen) { vc_build_lut(c); c->pal_gen = g_pal_gen; force = 1; }      /* Game Boy Color palette changed */
    if (!c->req_full && c->have_prev && !force) {
        y0 = -1;
        const size_t px = cur_fb32 ? 4 : 1;
        const uint8_t *fbp = cur_fb32 ? (const uint8_t *)cur_fb32 : cur_fb;
        for (int y = 0; y < FH; y++)
            if (memcmp(fbp + (size_t)y * FW * px, c->prev + (size_t)y * FW * px, (size_t)FW * px)) { y0 = y; break; }
        if (y0 < 0) return;
        for (y1 = FH - 1; y1 > y0; y1--)
            if (memcmp(fbp + (size_t)y1 * FW * px, c->prev + (size_t)y1 * FW * px, (size_t)FW * px)) break;
    }
    int bytes = c->bpp / 8, sc = g_scale;
    size_t rowlen = (size_t)FW * sc * bytes;
    size_t rows = (size_t)(y1 - y0 + 1) * sc;
    uint8_t *p = vc_reserve(c, 16 + rowlen * rows);
    p[0] = 0; p[1] = 0; put_be16(p + 2, 1);
    put_be16(p + 4, 0); put_be16(p + 6, (unsigned)(y0 * sc));
    put_be16(p + 8, (unsigned)(FW * sc)); put_be16(p + 10, (unsigned)rows);
    put_be32(p + 12, 0);
    uint8_t *d = p + 16;
    for (int y = y0; y <= y1; y++) {
        uint8_t *row = d;
        for (int x = 0; x < FW; x++) {
            uint32_t v;
            if (cur_fb32) {
                uint32_t rgb = cur_fb32[y * FW + x];
                v = ((((rgb >> 16) & 255) * c->rm / 255) << c->rs) | ((((rgb >> 8) & 255) * c->gm / 255) << c->gs) | (((rgb & 255) * c->bm / 255) << c->bs);
            } else v = c->lut[cur_fb[y * FW + x] & 63];
            for (int k = 0; k < sc; k++) { put_px(d, v, bytes, c->be); d += bytes; }
        }
        for (int k = 1; k < sc; k++) { memcpy(d, row, rowlen); d += rowlen; }
    }
    memcpy(c->prev, cur_fb32 ? (const void *)cur_fb32 : (const void *)cur_fb, (size_t)FW * FH * (cur_fb32 ? 4 : 1));
    c->have_prev = 1; c->req_pending = 0; c->req_full = 0;
}

static void vnc_updates(void)
{
    for (int i = 0; i < MAX_VC; i++)
        if (vcs[i]) {
            vc_try_update(vcs[i]);
            if (vc_flush(vcs[i]) < 0) vc_close(vcs[i]);
        }
}

/* RFB PointerEvent -> Zapper: position aims (framebuffer pixels / -scale), left button pulls the trigger */
static void zapper_pointer(unsigned mask, unsigned vx, unsigned vy)
{
    for (int i = 0; i < 2; i++) {
        Zapper *z = &zapper[i];
        if (!z->present) continue;
        unsigned x = vx / (unsigned)g_scale, y = vy / (unsigned)g_scale;
        z->x = (int)(x >= FBW ? FBW - 1 : x);
        z->y = (int)(y >= FBH ? FBH - 1 : y);
        int down = (mask & 1) != 0;
        if (down && !z->btn) {
            z->press_frame = host_frames;
            z->hold_until = host_frames + (uint64_t)key_hold;   /* touch taps are faster than a frame */
        }
        z->btn = down;
    }
}

/* returns -1 if the connection must be dropped */
static int vc_process(VncClient *c)
{
    size_t pos = 0;
    for (;;) {
        size_t avail = c->inlen - pos;
        uint8_t *p = c->in + pos;
        if (c->skip) {
            size_t n = avail < c->skip ? avail : c->skip;
            pos += n; c->skip -= n;
            if (c->skip) break;
            continue;
        }
        if (c->state == 0) {
            if (avail < 12) break;
            if (memcmp(p, "RFB 00", 6)) return -1;
            int minor = (p[8] - '0') * 100 + (p[9] - '0') * 10 + (p[10] - '0');
            c->ver = minor >= 8 ? 8 : minor >= 7 ? 7 : 3;
            pos += 12;
            if (c->ver == 3) { uint8_t m[4] = {0, 0, 0, 1}; vc_put(c, m, 4); c->state = 2; }
            else { uint8_t m[2] = {1, 1}; vc_put(c, m, 2); c->state = 1; }
        } else if (c->state == 1) {
            if (avail < 1) break;
            if (p[0] != 1) return -1;
            pos += 1;
            if (c->ver == 8) { uint8_t z[4] = {0, 0, 0, 0}; vc_put(c, z, 4); }
            c->state = 2;
        } else if (c->state == 2) {
            if (avail < 1) break;
            pos += 1;
            vc_server_init(c);
            c->state = 3;
        } else {
            if (avail < 1) break;
            switch (p[0]) {
            case 0: /* SetPixelFormat */
                if (avail < 20) goto done;
                if (!p[7] || (p[4] != 8 && p[4] != 16 && p[4] != 32)) return -1;
                c->bpp = p[4]; c->be = p[6] != 0;
                c->rm = get_be16(p + 8); c->gm = get_be16(p + 10); c->bm = get_be16(p + 12);
                c->rs = p[14]; c->gs = p[15]; c->bs = p[16];
                vc_build_lut(c);
                c->have_prev = 0;
                pos += 20;
                break;
            case 2: { /* SetEncodings */
                if (avail < 4) goto done;
                size_t total = 4 + 4 * (size_t)get_be16(p + 2);
                if (avail < total) goto done;
                pos += total;
                break;
            }
            case 3: /* FramebufferUpdateRequest */
                if (avail < 10) goto done;
                c->req_pending = 1;
                if (!p[1]) c->req_full = 1;
                pos += 10;
                break;
            case 4: /* KeyEvent */
                if (avail < 8) goto done;
                handle_key(get_be32(p + 4), p[1]);
                pos += 8;
                break;
            case 5: /* PointerEvent */
                if (avail < 6) goto done;
                if (mapper_desk && machine == MACH_NES && nd_id[ND_MOUSE][0]) {      /* absolute VNC pointer -> relative USB mouse */
                    static int lx, ly, synced, lb;
                    static const VncClient *who;
                    int x = (int)get_be16(p + 2) / g_scale, y = (int)get_be16(p + 4) / g_scale, m = p[1];
                    int b = (m & 1) | ((m & 4) ? 2 : 0);
                    if (!synced || who != c) { adp_mouse(-512, -512, lb ^ 4); lx = ly = 0; synced = 1; who = c; }  /* home to 0,0; the unused bit 2 stops the next move merging into it */
                    adp_mouse(x - lx, y - ly, lb);
                    if (b != lb) adp_mouse(0, 0, b);
                    if (m & 8 && D.wheel > -127) D.wheel--;
                    if (m & 16 && D.wheel < 127) D.wheel++;
                    lx = x; ly = y; lb = b;
                } else zapper_pointer(p[1], get_be16(p + 2), get_be16(p + 4));
                pos += 6;
                break;
            case 6: /* ClientCutText */
                if (avail < 8) goto done;
                c->skip = get_be32(p + 4);
                pos += 8;
                break;
            default:
                return -1;
            }
        }
    }
done:
    if (pos) {
        memmove(c->in, c->in + pos, c->inlen - pos);
        c->inlen -= pos;
    }
    return 0;
}

static int vc_read(VncClient *c)
{
    if (c->incap - c->inlen < 4096) {
        c->incap = c->incap ? c->incap * 2 : 8192;
        c->in = realloc(c->in, c->incap);
    }
    ssize_t n = read(c->fd, c->in + c->inlen, c->incap - c->inlen);
    if (n == 0) return -1;
    if (n < 0) return (errno == EAGAIN || errno == EINTR) ? 0 : -1;
    c->inlen += (size_t)n;
    return vc_process(c);
}

static void vnc_accept(void)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    int fd = accept(vnc_fd, (struct sockaddr *)&sa, &sl);
    if (fd < 0) return;
    int slot = -1;
    for (int i = 0; i < MAX_VC; i++) if (!vcs[i]) { slot = i; break; }
    if (slot < 0) { close(fd); return; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    VncClient *c = calloc(1, sizeof *c);
    c->fd = fd;
    vc_default_format(c);
    snprintf(c->peer, sizeof c->peer, "%s:%d", inet_ntoa(sa.sin_addr), ntohs(sa.sin_port));
    vcs[slot] = c;
    vc_put(c, "RFB 003.008\n", 12);
    vc_flush(c);
}

static void vnc_listen(const char *spec)
{
    char host[128] = "127.0.0.1";
    const char *colon = strrchr(spec, ':');
    int disp = 0;
    if (!colon) die("-vnc: expected [host]:display, got '%s'", spec);
    if (colon != spec) { snprintf(host, sizeof host, "%.*s", (int)(colon - spec), spec); }
    disp = atoi(colon + 1);
    int port = (disp >= 0 && disp < 100) ? 5900 + disp : disp;
    if (!strcmp(host, "localhost")) snprintf(host, sizeof host, "127.0.0.1");
    vnc_fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(vnc_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (!inet_aton(host, &sa.sin_addr)) die("-vnc: bad host '%s' (use an IPv4 address)", host);
    if (bind(vnc_fd, (struct sockaddr *)&sa, sizeof sa) || listen(vnc_fd, 8))
        die("-vnc: cannot listen on %s:%d: %s", host, port, strerror(errno));
    fcntl(vnc_fd, F_SETFL, fcntl(vnc_fd, F_GETFL) | O_NONBLOCK);
    snprintf(vnc_addr, sizeof vnc_addr, "%s:%d", host, port);
}

/* ------------------------------------------------------------------ */
/* Audio backends: PulseAudio (libpulse-simple loaded at run time) / WAV */
/* ------------------------------------------------------------------ */
typedef struct { int format; uint32_t rate; uint8_t channels; } pa_sample_spec_t;
typedef struct { uint32_t maxlength, tlength, prebuf, minreq, fragsize; } pa_buffer_attr_t;
enum { AK_NONE, AK_PA, AK_WAV };
typedef struct { char id[32], server[128], path[256]; int kind; unsigned freq, buflen_us; } AudioDev;

static AudioDev audiodevs[4];
static int naudiodevs;
static char machine_audiodev[32];
static const AudioDev *audio_dev;
static void *pa_h;
static void *(*p_new)(const char *, const char *, int, const char *, const char *, const pa_sample_spec_t *,
                      const void *, const pa_buffer_attr_t *, int *);
static int (*p_write)(void *, const void *, size_t, int *);
static void (*p_free)(void *);
static const char *(*p_strerror)(int);
static FILE *wavf;
static uint64_t wav_bytes;
#define RING 65536
static int16_t ring[RING];
static uint32_t ring_head, ring_tail;
static pthread_mutex_t ring_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t audio_thr;
static volatile int audio_quit, audio_dead, audio_thr_on;
static uint64_t audio_samples, audio_dropped;
static int16_t obuf[1024];
static int obuf_n;

static void audio_flush(void)
{
    if (!obuf_n) return;
    if (audio_dev && audio_dev->kind == AK_WAV && wavf) {
        fwrite(obuf, 2, (size_t)obuf_n, wavf);
        wav_bytes += (uint64_t)obuf_n * 2;
    } else if (audio_dev && audio_dev->kind == AK_PA && !audio_dead) {
        pthread_mutex_lock(&ring_mu);
        for (int i = 0; i < obuf_n; i++) {
            if (ring_head - ring_tail < RING) ring[ring_head++ & (RING - 1)] = obuf[i];
            else audio_dropped++;
        }
        pthread_mutex_unlock(&ring_mu);
    }
    audio_samples += (uint64_t)obuf_n;
    obuf_n = 0;
}

static void audio_emit(int16_t s)
{
    obuf[obuf_n++] = s;
    if (obuf_n == (int)(sizeof obuf / sizeof *obuf)) audio_flush();
}

static void *audio_thread(void *arg)
{
    (void)arg;
    int chunk = (int)(audio_rate / 50); /* 20 ms */
    int16_t *buf = malloc((size_t)chunk * 2);
    while (!audio_quit) {
        pthread_mutex_lock(&ring_mu);
        uint32_t avail = ring_head - ring_tail;
        if (avail > audio_rate / 4) { /* more than 250 ms queued: skip ahead, keep 80 ms */
            uint32_t keep = audio_rate / 12;
            audio_dropped += avail - keep;
            ring_tail = ring_head - keep;
            avail = keep;
        }
        int n = avail < (uint32_t)chunk ? (int)avail : chunk;
        for (int i = 0; i < n; i++) buf[i] = ring[(ring_tail + (uint32_t)i) & (RING - 1)];
        ring_tail += (uint32_t)n;
        pthread_mutex_unlock(&ring_mu);
        if (n < chunk) memset(buf + n, 0, (size_t)(chunk - n) * 2);
        int err = 0;
        if (p_write(pa_h, buf, (size_t)chunk * 2, &err) < 0) {
            fprintf(stderr, "vnes: PulseAudio write failed (%s); audio disabled\n", p_strerror ? p_strerror(err) : "error");
            audio_dead = 1;
            break;
        }
    }
    free(buf);
    return NULL;
}

static void le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void wav_header(FILE *f, uint32_t rate, uint64_t bytes)
{
    uint8_t h[44];
    memcpy(h, "RIFF", 4); le32(h + 4, (uint32_t)(36 + bytes)); memcpy(h + 8, "WAVEfmt ", 8);
    le32(h + 16, 16); h[20] = 1; h[21] = 0; h[22] = 1; h[23] = 0;
    le32(h + 24, rate); le32(h + 28, rate * 2); h[32] = 2; h[33] = 0; h[34] = 16; h[35] = 0;
    memcpy(h + 36, "data", 4); le32(h + 40, (uint32_t)bytes);
    fwrite(h, 1, 44, f);
}

static void audio_setup(void)
{
    apu_init_tables();
    const AudioDev *dev = NULL;
    if (machine_audiodev[0]) {
        for (int i = 0; i < naudiodevs; i++) if (!strcmp(audiodevs[i].id, machine_audiodev)) dev = &audiodevs[i];
        if (!dev) die("-machine: audiodev '%s' not found (declare it with -audiodev <driver>,id=%s)", machine_audiodev, machine_audiodev);
    } else if (naudiodevs) {
        logmsg("note: -audiodev '%s' is not attached to the machine, so there is no sound; add -machine nes-ntsc,audiodev=%s",
               audiodevs[0].id, audiodevs[0].id);
    }
    if (!dev || dev->kind == AK_NONE) return;
    audio_dev = dev;
    audio_rate = dev->freq;
    if (dev->kind == AK_WAV) {
        wavf = fopen(dev->path, "wb");
        if (!wavf) die("-audiodev wav: cannot write '%s': %s", dev->path, strerror(errno));
        wav_header(wavf, audio_rate, 0);
    } else {
        pa_h = dlopen("libpulse-simple.so.0", RTLD_NOW);
        if (!pa_h) pa_h = dlopen("libpulse-simple.so", RTLD_NOW);
        if (!pa_h)
            die("-audiodev pa: cannot load libpulse-simple (%s); install PulseAudio client libraries "
                "(Debian/Ubuntu: libpulse0, Termux: pkg install pulseaudio)", dlerror());
        void *h = pa_h;
        p_new = (void *(*)(const char *, const char *, int, const char *, const char *, const pa_sample_spec_t *,
                           const void *, const pa_buffer_attr_t *, int *))dlsym(h, "pa_simple_new");
        p_write = (int (*)(void *, const void *, size_t, int *))dlsym(h, "pa_simple_write");
        p_free = (void (*)(void *))dlsym(h, "pa_simple_free");
        p_strerror = (const char *(*)(int))dlsym(h, "pa_strerror");
        if (!p_new || !p_write || !p_free) die("-audiodev pa: libpulse-simple is missing required symbols");
        pa_sample_spec_t ss = {3 /* S16LE */, audio_rate, 1};
        pa_buffer_attr_t at = {(uint32_t)-1, (uint32_t)((uint64_t)audio_rate * 2 * dev->buflen_us / 1000000), (uint32_t)-1,
                               (uint32_t)-1, (uint32_t)-1};
        int err = 0;
        pa_h = p_new(dev->server[0] ? dev->server : NULL, "VNES", 1 /* playback */, NULL, "NES audio", &ss, NULL, &at, &err);
        if (!pa_h)
            die("-audiodev pa: cannot connect to PulseAudio server '%s': %s\n"
                "      (the server must accept TCP, e.g. pactl load-module module-native-protocol-tcp auth-ip-acl=127.0.0.1)",
                dev->server[0] ? dev->server : "default", p_strerror ? p_strerror(err) : "connection failed");
        if (pthread_create(&audio_thr, NULL, audio_thread, NULL)) die("cannot start audio thread");
        audio_thr_on = 1;
    }
    audio_on = 1;
}

static void audio_shutdown(void)
{
    if (!audio_dev) return;
    audio_flush();
    audio_on = 0;
    if (audio_dev->kind == AK_PA && audio_thr_on) {
        audio_quit = 1;
        pthread_join(audio_thr, NULL);
        if (p_free && pa_h) p_free(pa_h);
    } else if (audio_dev->kind == AK_WAV && wavf) {
        fseek(wavf, 0, SEEK_SET);
        wav_header(wavf, audio_rate, wav_bytes);
        fclose(wavf);
        wavf = NULL;
    }
}

static void audiodev_parse(char *spec)
{
    if (naudiodevs >= 4) die("too many -audiodev options");
    AudioDev *d = &audiodevs[naudiodevs];
    memset(d, 0, sizeof *d);
    d->freq = 44100; d->buflen_us = 60000;
    char *save = NULL, *drv = strtok_r(spec, ",", &save);
    if (!drv) die("-audiodev: missing driver");
    if (!strcmp(drv, "pa")) d->kind = AK_PA;
    else if (!strcmp(drv, "wav")) d->kind = AK_WAV;
    else if (!strcmp(drv, "none")) d->kind = AK_NONE;
    else die("-audiodev: driver '%s' is not supported (use pa, wav or none)", drv);
    for (char *tok = strtok_r(NULL, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) die("-audiodev: expected key=value, got '%s'", tok);
        *eq = 0;
        const char *k = tok, *v = eq + 1;
        if (!strcmp(k, "id")) snprintf(d->id, sizeof d->id, "%s", v);
        else if (!strcmp(k, "server")) snprintf(d->server, sizeof d->server, "%s", v);
        else if (!strcmp(k, "path")) snprintf(d->path, sizeof d->path, "%s", v);
        else if (!strcmp(k, "out.frequency") || !strcmp(k, "frequency")) {
            d->freq = (unsigned)atoi(v);
            if (d->freq < 8000 || d->freq > 192000) die("-audiodev: frequency must be 8000..192000");
        } else if (!strcmp(k, "out.buffer-length") || !strcmp(k, "buffer-length")) {
            d->buflen_us = (unsigned)atoi(v);
            if (d->buflen_us < 10000 || d->buflen_us > 2000000) die("-audiodev: buffer-length must be 10000..2000000 (microseconds)");
        }
        /* other QEMU audiodev properties (out.channels, out.format, timer-period, ...) are accepted and ignored */
    }
    if (!d->id[0]) die("-audiodev: id= is required");
    if (d->kind == AK_WAV && !d->path[0]) snprintf(d->path, sizeof d->path, "qemu.wav");
    naudiodevs++;
}

/* ================================================================== */
/* Game Boy (DMG-01): Sharp LR35902 @ 4.194304 MHz, 160x144 LCD        */
/* ================================================================== */
#define GB_FRAME_CYC 70224
#define GBF_Z 0x80
#define GBF_N 0x40
#define GBF_H 0x20
#define GBF_C 0x10

/* ---- cartridge ---------------------------------------------------- */
static uint8_t *gb_rom;
static size_t gb_rom_size, gb_cram_size;
static int gb_mbc;                           /* 0 none, 1, 2, 3, 5 */
static int gb_has_rtc, gb_cart_type, gb_logo_ok, gb_hdr_sum_ok;
static uint8_t gb_bios[2304];
static uint8_t gb_rd_raw(uint16_t a);
#define gb_rd_raw_fwd gb_rd_raw
static int gb_bios_size, gb_cgb_hw;
static int gb_bios_loaded;
static char gb_bios_path[1024];
static uint32_t gb_bios_crc;
static const uint32_t gb_pal_green[4] = {0xE0F8D0, 0x88C070, 0x346856, 0x081820};
static const uint32_t gb_pal_gray[4] = {0xFFFFFF, 0xAAAAAA, 0x555555, 0x000000};
static uint32_t gb_pal64[64];

static const uint8_t gb_logo[48] = {
    0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B, 0x03, 0x73, 0x00, 0x83, 0x00, 0x0C, 0x00, 0x0D,
    0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E, 0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99,
    0xBB, 0xBB, 0x67, 0x63, 0x6E, 0x0E, 0xEC, 0xCC, 0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E};

static void gb_set_palette(const char *name)
{
    const uint32_t *p = gb_pal_green;
    if (name && !strcmp(name, "gray")) p = gb_pal_gray;
    else if (name && strcmp(name, "green")) die("-palette: unknown palette '%s' (use green or gray)", name);
    for (int i = 0; i < 64; i++) gb_pal64[i] = p[i & 3];
}

static const char *gb_mapper_name(void)
{
    switch (gb_mbc) {
    case 1: return "MBC1"; case 2: return "MBC2"; case 3: return "MBC3"; case 5: return "MBC5";
    default: return "none (32 KiB ROM)";
    }
}

static void gb_load_rom(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open ROM '%s': %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0x150) die("'%s' is too small to be a Game Boy ROM", path);
    size_t cap = 32768;
    while (cap < (size_t)sz) cap <<= 1;
    if (cap > (8u << 20)) die("'%s': Game Boy ROMs larger than 8 MiB are not supported", path);
    gb_rom = malloc(cap);
    memset(gb_rom, 0xFF, cap);
    if (fread(gb_rom, 1, (size_t)sz, f) != (size_t)sz) die("read error on '%s'", path);
    fclose(f);
    gb_rom_size = cap;
    rom_crc = crc32_update(0, gb_rom, (size_t)sz);
    snprintf(rom_path, sizeof rom_path, "%s", path);

    gb_cart_type = gb_rom[0x147];
    int ram = 0, bat = 0;
    switch (gb_cart_type) {
    case 0x00: gb_mbc = 0; break;
    case 0x01: gb_mbc = 1; break;
    case 0x02: gb_mbc = 1; ram = 1; break;
    case 0x03: gb_mbc = 1; ram = 1; bat = 1; break;
    case 0x05: gb_mbc = 2; ram = 1; break;
    case 0x06: gb_mbc = 2; ram = 1; bat = 1; break;
    case 0x08: gb_mbc = 0; ram = 1; break;
    case 0x09: gb_mbc = 0; ram = 1; bat = 1; break;
    case 0x0F: gb_mbc = 3; gb_has_rtc = 1; bat = 1; break;
    case 0x10: gb_mbc = 3; gb_has_rtc = 1; ram = 1; bat = 1; break;
    case 0x11: gb_mbc = 3; break;
    case 0x12: gb_mbc = 3; ram = 1; break;
    case 0x13: gb_mbc = 3; ram = 1; bat = 1; break;
    case 0x19: case 0x1C: gb_mbc = 5; break;
    case 0x1A: case 0x1D: gb_mbc = 5; ram = 1; break;
    case 0x1B: case 0x1E: gb_mbc = 5; ram = 1; bat = 1; break;
    default: die("'%s': unsupported cartridge type 0x%02X (supported: ROM only, MBC1, MBC2, MBC3, MBC5)", path, gb_cart_type);
    }
    static const size_t ram_sizes[6] = {0, 2048, 8192, 32768, 131072, 65536};
    size_t rs = gb_rom[0x149] < 6 ? ram_sizes[gb_rom[0x149]] : 0;
    if (gb_mbc == 2) rs = 512;                 /* MBC2 has 512 x 4 bit built in */
    else if (ram && !rs) rs = 8192;            /* header says RAM but gives no size: use the usual 8 KiB */
    gb_cram_size = rs;
    hdr_battery = bat;

    gb_logo_ok = !memcmp(gb_rom + 0x104, gb_logo, 48);
    uint8_t x = 0;
    for (int i = 0x134; i <= 0x14C; i++) x = (uint8_t)(x - gb_rom[i] - 1);
    gb_hdr_sum_ok = x == gb_rom[0x14D];
    logmsg("%s: %s, ROM %zu KiB, cart RAM %zu bytes%s%s", path, gb_mapper_name(), gb_rom_size / 1024, gb_cram_size,
           bat ? ", battery" : "", gb_has_rtc ? ", RTC" : "");
    if (!gb_logo_ok) logmsg("warning: the Nintendo logo in the header is wrong, the boot ROM will refuse to start this cartridge");
    else if (!gb_hdr_sum_ok) logmsg("warning: header checksum is wrong, the boot ROM will refuse to start this cartridge");
}

static const char *gb_bios_name(uint32_t crc)
{
    switch (crc) {
    case 0x59C8598E: return "DMG boot ROM (final revision, DMG-CPU B and later)";
    case 0xC2F5CC97: return "DMG0 boot ROM (earliest revision, DMG-CPU)";
    case 0x41884E46: return "CGB boot ROM (Game Boy Color)";
    default: return gb_bios_size == 2304 ? "unrecognised CGB-style boot ROM" : "unrecognised DMG-style boot ROM";
    }
}

static void gb_load_bios(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("-bios: cannot open '%s': %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz != 256 && sz != 2304) die("-bios: '%s' is %ld bytes; a DMG boot ROM is 256 bytes, a Game Boy Color boot ROM 2304 bytes", path, sz);
    if (fread(gb_bios, 1, (size_t)sz, f) != (size_t)sz) die("-bios: read error on '%s'", path);
    fclose(f);
    gb_bios_size = (int)sz;
    gb_cgb_hw = sz == 2304;
    gb_bios_crc = crc32_update(0, gb_bios, (size_t)sz);
    snprintf(gb_bios_path, sizeof gb_bios_path, "%s", path);
    gb_bios_loaded = 1;
    logmsg("boot ROM %s: %s, crc32 %08x", path, gb_bios_name(gb_bios_crc), gb_bios_crc);
    if (gb_cgb_hw) logmsg("running as a Game Boy Color (CGB boot ROM)");
}

/* ---- cartridge mapper ---------------------------------------------- */
static inline uint8_t gb_rom_rd(unsigned bank, uint16_t a)
{
    return gb_rom[((size_t)bank * 16384 + (a & 0x3FFF)) & (gb_rom_size - 1)];
}

static uint8_t gb_cart_rd(uint16_t a)                 /* $0000-$7FFF */
{
    unsigned bank;
    if (a < 0x4000) {
        bank = (gb_mbc == 1 && G.mbc_mode) ? (unsigned)(G.ram_bank & 3) << 5 : 0;
        return gb_rom_rd(bank, a);
    }
    switch (gb_mbc) {
    case 1: bank = (G.rom_bank & 0x1F) ? (unsigned)(G.rom_bank & 0x1F) : 1; bank |= (unsigned)(G.ram_bank & 3) << 5; break;
    case 2: bank = (G.rom_bank & 0xF) ? (unsigned)(G.rom_bank & 0xF) : 1; break;
    case 3: bank = (G.rom_bank & 0x7F) ? (unsigned)(G.rom_bank & 0x7F) : 1; break;
    case 5: bank = G.rom_bank & 0x1FF; break;
    default: bank = 1; break;
    }
    return gb_rom_rd(bank, a);
}

static void gb_cart_wr(uint16_t a, uint8_t v)         /* $0000-$7FFF */
{
    switch (gb_mbc) {
    case 1:
        if (a < 0x2000) G.ram_en = (v & 0xF) == 0xA;
        else if (a < 0x4000) G.rom_bank = v & 0x1F;
        else if (a < 0x6000) G.ram_bank = v & 3;
        else G.mbc_mode = v & 1;
        break;
    case 2:
        if (a < 0x4000) { if (a & 0x100) G.rom_bank = v & 0xF; else G.ram_en = (v & 0xF) == 0xA; }
        break;
    case 3:
        if (a < 0x2000) G.ram_en = (v & 0xF) == 0xA;
        else if (a < 0x4000) G.rom_bank = v & 0x7F;
        else if (a < 0x6000) G.ram_bank = v;
        else {
            if (G.latch_state == 0 && v == 1) memcpy(G.rtc_latch, G.rtc, sizeof G.rtc);
            G.latch_state = v;
        }
        break;
    case 5:
        if (a < 0x2000) G.ram_en = (v & 0xF) == 0xA;
        else if (a < 0x3000) G.rom_bank = (uint16_t)((G.rom_bank & 0x100) | v);
        else if (a < 0x4000) G.rom_bank = (uint16_t)((G.rom_bank & 0xFF) | ((v & 1) << 8));
        else if (a < 0x6000) G.ram_bank = v & 0xF;
        break;
    default: break;
    }
}

static size_t gb_ram_index(uint16_t a)
{
    unsigned bank = gb_mbc == 1 ? (G.mbc_mode ? (unsigned)(G.ram_bank & 3) : 0u)
                                : (unsigned)(G.ram_bank & (gb_mbc == 5 ? 0xF : 3));
    return ((size_t)bank * 8192 + (a & 0x1FFF)) % gb_cram_size;
}

static uint8_t gb_ram_rd(uint16_t a)                  /* $A000-$BFFF */
{
    if (!G.ram_en) return 0xFF;
    if (gb_mbc == 2) return (uint8_t)(G.cram[a & 0x1FF] | 0xF0);
    if (gb_mbc == 3 && G.ram_bank >= 8) return G.ram_bank <= 0x0C ? G.rtc_latch[G.ram_bank - 8] : 0xFF;
    if (!gb_cram_size) return 0xFF;
    return G.cram[gb_ram_index(a)];
}

static void gb_ram_wr(uint16_t a, uint8_t v)
{
    if (!G.ram_en) return;
    if (gb_mbc == 2) { G.cram[a & 0x1FF] = v & 0xF; return; }
    if (gb_mbc == 3 && G.ram_bank >= 8) {
        if (G.ram_bank <= 0x0C) G.rtc[G.ram_bank - 8] = v;
        return;
    }
    if (!gb_cram_size) return;
    G.cram[gb_ram_index(a)] = v;
}

static void gb_rtc_second(void)
{
    if (G.rtc[4] & 0x40) return;                        /* halted */
    if (++G.rtc[0] < 60) return;
    G.rtc[0] = 0;
    if (++G.rtc[1] < 60) return;
    G.rtc[1] = 0;
    if (++G.rtc[2] < 24) return;
    G.rtc[2] = 0;
    unsigned d = (unsigned)(G.rtc[3] | ((G.rtc[4] & 1) << 8)) + 1;
    if (d > 511) { d = 0; G.rtc[4] |= 0x80; }
    G.rtc[3] = (uint8_t)d;
    G.rtc[4] = (uint8_t)((G.rtc[4] & 0xFE) | (d >> 8));
}

/* ---- timer --------------------------------------------------------- */
static const uint16_t gb_tmask[4] = {0x200, 0x08, 0x20, 0x80};

static void gb_tima_inc(void)
{
    if (++G.tima == 0) { G.tima = 0; G.tima_rel = 4; }  /* reload from TMA one M-cycle later */
}

/* ---- APU ----------------------------------------------------------- */
static const uint8_t gb_duty_pat[4] = {0x01, 0x81, 0x87, 0x7E};
static const uint8_t gb_nr_mask[0x16] = {0x80, 0x3F, 0x00, 0xFF, 0xBF, 0xFF, 0x3F, 0x00, 0xFF, 0xBF, 0x7F,
                                         0xFF, 0x9F, 0xFF, 0xBF, 0xFF, 0xFF, 0x00, 0x00, 0xBF, 0x00, 0x00};

static int gb_noise_period(void)
{
    int d = G.nr[0x12] & 7;
    int sh = G.nr[0x12] >> 4;
    return (d ? d * 16 : 8) << sh;
}

static int gb_sweep_calc(void)
{
    GbCh *c = &G.ch[0];
    int d = c->sw_shadow >> c->sw_shift;
    int nf = c->sw_neg ? c->sw_shadow - d : c->sw_shadow + d;
    if (nf > 2047) c->on = 0;
    return nf;
}

static void gb_apu_trigger(int n)
{
    GbCh *c = &G.ch[n];
    c->on = c->dac;
    if (c->len == 0) {
        c->len = n == 2 ? 256 : 64;
        if (c->len_en && (G.fs_step & 1)) c->len--;
    }
    switch (n) {
    case 0: case 1: c->timer = (2048 - c->freq) * 4; break;
    case 2: c->timer = (2048 - c->freq) * 2 + 6; c->pos = 0; break;
    default: c->timer = gb_noise_period(); c->lfsr = 0x7FFF; break;
    }
    if (n != 2) { c->vol = c->env_init; c->env_cnt = c->env_per ? c->env_per : 8; }
    if (n == 0) {
        c->sw_shadow = c->freq;
        c->sw_cnt = c->sw_per ? c->sw_per : 8;
        c->sw_en = c->sw_per || c->sw_shift;
        if (c->sw_shift) gb_sweep_calc();
    }
}

static void gb_apu_power(int on)
{
    if (on) { G.apu_on = 1; G.fs_step = 0; G.fs_cnt = 0; return; }
    G.apu_on = 0;
    memset(G.nr, 0, sizeof G.nr);
    memset(G.ch, 0, sizeof G.ch);
}

static void gb_apu_write(uint16_t a, uint8_t v)
{
    if (a >= 0xFF30) { G.wave[a - 0xFF30] = v; return; }
    if (a == 0xFF26) {
        int on = (v & 0x80) != 0;
        if (on != G.apu_on) gb_apu_power(on);
        return;
    }
    if (!G.apu_on) return;
    int i = a - 0xFF10;
    G.nr[i] = v;
    GbCh *c;
    switch (a) {
    case 0xFF10: c = &G.ch[0]; c->sw_per = (v >> 4) & 7; c->sw_neg = (v >> 3) & 1; c->sw_shift = v & 7; break;
    case 0xFF11: case 0xFF16:
        c = &G.ch[a == 0xFF11 ? 0 : 1]; c->duty = v >> 6; c->len = (uint16_t)(64 - (v & 63)); break;
    case 0xFF12: case 0xFF17: case 0xFF21:
        c = &G.ch[a == 0xFF12 ? 0 : a == 0xFF17 ? 1 : 3];
        c->env_init = v >> 4; c->env_add = (v >> 3) & 1; c->env_per = v & 7;
        c->dac = (v & 0xF8) != 0;
        if (!c->dac) c->on = 0;
        break;
    case 0xFF13: case 0xFF18: case 0xFF1D:
        c = &G.ch[a == 0xFF13 ? 0 : a == 0xFF18 ? 1 : 2]; c->freq = (uint16_t)((c->freq & 0x700) | v); break;
    case 0xFF14: case 0xFF19: case 0xFF1E: case 0xFF23: {
        int n = a == 0xFF14 ? 0 : a == 0xFF19 ? 1 : a == 0xFF1E ? 2 : 3;
        c = &G.ch[n];
        if (n != 3) c->freq = (uint16_t)((c->freq & 0xFF) | ((v & 7) << 8));
        int was = c->len_en;
        c->len_en = (v >> 6) & 1;
        if (!was && c->len_en && (G.fs_step & 1) && c->len) {
            if (--c->len == 0 && !(v & 0x80)) c->on = 0;      /* extra length clock */
        }
        if (v & 0x80) gb_apu_trigger(n);
        break;
    }
    case 0xFF1A: c = &G.ch[2]; c->dac = (v & 0x80) != 0; if (!c->dac) c->on = 0; break;
    case 0xFF1B: G.ch[2].len = (uint16_t)(256 - v); break;
    case 0xFF1C: G.ch[2].wv_vol = (v >> 5) & 3; break;
    case 0xFF20: G.ch[3].len = (uint16_t)(64 - (v & 63)); break;
    default: break;                                              /* NR50, NR51, unused */
    }
}

static uint8_t gb_apu_read(uint16_t a)
{
    if (a >= 0xFF30) return G.wave[a - 0xFF30];
    if (a == 0xFF26)
        return (uint8_t)(0x70 | (G.apu_on << 7) | G.ch[0].on | (G.ch[1].on << 1) | (G.ch[2].on << 2) | (G.ch[3].on << 3));
    if (a > 0xFF25) return 0xFF;
    return (uint8_t)(G.nr[a - 0xFF10] | gb_nr_mask[a - 0xFF10]);
}

static void gb_apu_fs_clock(void)
{
    int s = G.fs_step;
    G.fs_step = (uint8_t)((s + 1) & 7);
    if (!(s & 1))                                                /* length: steps 0 2 4 6 */
        for (int n = 0; n < 4; n++) {
            GbCh *c = &G.ch[n];
            if (c->len_en && c->len && --c->len == 0) c->on = 0;
        }
    if (s == 2 || s == 6) {                                      /* sweep */
        GbCh *c = &G.ch[0];
        if (c->sw_cnt && --c->sw_cnt == 0) {
            c->sw_cnt = c->sw_per ? c->sw_per : 8;
            if (c->sw_en && c->sw_per) {
                int nf = gb_sweep_calc();
                if (nf <= 2047 && c->sw_shift) {
                    c->sw_shadow = (uint16_t)nf; c->freq = (uint16_t)nf;
                    G.nr[3] = (uint8_t)nf; G.nr[4] = (uint8_t)((G.nr[4] & 0xF8) | (nf >> 8));
                    gb_sweep_calc();
                }
            }
        }
    }
    if (s == 7)                                                  /* envelope */
        for (int n = 0; n < 4; n++) {
            if (n == 2) continue;
            GbCh *c = &G.ch[n];
            if (!c->env_per || !c->on) continue;
            if (--c->env_cnt == 0) {
                c->env_cnt = c->env_per;
                if (c->env_add && c->vol < 15) c->vol++;
                else if (!c->env_add && c->vol > 0) c->vol--;
            }
        }
}

static void gb_apu_step(void)               /* one M-cycle = 4 T-cycles */
{
    if (G.apu_on) {
        G.fs_cnt += 4;
        if (G.fs_cnt >= 8192) { G.fs_cnt -= 8192; gb_apu_fs_clock(); }
        for (int n = 0; n < 2; n++) {
            GbCh *c = &G.ch[n];
            if (!c->on) continue;
            c->timer -= 4;
            while (c->timer <= 0) { c->timer += (2048 - c->freq) * 4; c->pos = (c->pos + 1) & 7; }
        }
        GbCh *w = &G.ch[2];
        if (w->on) {
            w->timer -= 4;
            while (w->timer <= 0) { w->timer += (2048 - w->freq) * 2; w->pos = (w->pos + 1) & 31; }
        }
        GbCh *nz = &G.ch[3];
        if (nz->on) {
            nz->timer -= 4;
            while (nz->timer <= 0) {
                nz->timer += gb_noise_period();
                unsigned x = (nz->lfsr ^ (nz->lfsr >> 1)) & 1;
                nz->lfsr = (uint16_t)((nz->lfsr >> 1) | (x << 14));
                if (G.nr[0x12] & 8) nz->lfsr = (uint16_t)((nz->lfsr & ~0x40) | (x << 6));
            }
        }
    }
    if (!audio_on) return;
    int out[4] = {0, 0, 0, 0};
    if (G.apu_on) {
        for (int n = 0; n < 2; n++) {
            GbCh *c = &G.ch[n];
            if (c->on && c->dac && ((gb_duty_pat[c->duty] >> (7 - c->pos)) & 1)) out[n] = c->vol;
        }
        GbCh *w = &G.ch[2];
        if (w->on && w->dac && w->wv_vol) {
            unsigned s = G.wave[w->pos >> 1];
            s = (w->pos & 1) ? (s & 0xF) : (s >> 4);
            out[2] = (int)(s >> (w->wv_vol - 1));
        }
        GbCh *nz = &G.ch[3];
        if (nz->on && nz->dac && !(nz->lfsr & 1)) out[3] = nz->vol;
    }
    int l = 0, r = 0;
    for (int n = 0; n < 4; n++) {
        if (G.nr[0x15] & (0x10 << n)) l += out[n];
        if (G.nr[0x15] & (1 << n)) r += out[n];
    }
    l *= ((G.nr[0x14] >> 4) & 7) + 1;
    r *= (G.nr[0x14] & 7) + 1;
    G.mix_acc += (l + r) * 0.5;
    G.mix_n++;
    G.mix_phase += audio_rate;
    if (G.mix_phase >= 1048576.0) {
        G.mix_phase -= 1048576.0;
        double in = G.mix_acc / G.mix_n;
        G.mix_acc = 0; G.mix_n = 0;
        double o = in - G.hp_in + 0.996 * G.hp_out;      /* DC blocking, like the capacitor on the real output */
        G.hp_in = in; G.hp_out = o;
        double v = o * 40.0;
        audio_emit((int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
    }
}

/* ---- joypad -------------------------------------------------------- */
static uint8_t gb_p1_lines(void)
{
    uint8_t pad = pad_cur(0), lines = 0x0F;
    if (!(G.p1sel & 0x20)) {                                     /* buttons */
        if (pad & BTN_A) lines &= (uint8_t)~1;
        if (pad & BTN_B) lines &= (uint8_t)~2;
        if (pad & BTN_SELECT) lines &= (uint8_t)~4;
        if (pad & BTN_START) lines &= (uint8_t)~8;
    }
    if (!(G.p1sel & 0x10)) {                                     /* d-pad */
        if (pad & BTN_RIGHT) lines &= (uint8_t)~1;
        if (pad & BTN_LEFT) lines &= (uint8_t)~2;
        if (pad & BTN_UP) lines &= (uint8_t)~4;
        if (pad & BTN_DOWN) lines &= (uint8_t)~8;
    }
    return lines;
}

static void gb_joy_poll(void)
{
    uint8_t cur = gb_p1_lines();
    if ((G.p1_last & (uint8_t)~cur) & 0x0F) G.iflag |= 0x10;     /* a selected line went high -> low */
    G.p1_last = cur;
}

/* ---- Game Boy Color helpers ---------------------------------------- */
static inline size_t gb_wram_idx(uint16_t a)
{
    a &= 0x1FFF;
    if (a < 0x1000 || !gb_cgb_hw) return a;
    unsigned b = (unsigned)(G.svbk & 7);
    if (!b) b = 1;
    return (size_t)b * 0x1000 + (a & 0xFFF);
}

static inline uint8_t gb_exp5(unsigned c) { return (uint8_t)((c << 3) | (c >> 2)); }

/* the VNC / screendump palette is the CRAM contents at the start of V-Blank (the frame buffer holds CRAM indices) */
static void gb_pal_snapshot(void)
{
    if (!gb_cgb_hw) return;
    int changed = 0;
    for (int i = 0; i < 64; i++) {
        const uint8_t *p = i < 32 ? &G.bgpal[i * 2] : &G.obpal[(i - 32) * 2];
        unsigned c = (unsigned)(p[0] | (p[1] << 8));
        uint32_t rgb = ((uint32_t)gb_exp5(c & 31) << 16) | ((uint32_t)gb_exp5((c >> 5) & 31) << 8) | gb_exp5((c >> 10) & 31);
        if (gb_pal64[i] != rgb) { gb_pal64[i] = rgb; changed = 1; }
    }
    if (changed) g_pal_gen++;
}

static void gb_hdma_block(void)                                  /* copy 16 bytes into the current VRAM bank */
{
    for (int i = 0; i < 16; i++) {
        uint8_t b = gb_rd_raw_fwd(G.hdma_src);
        G.vram[(size_t)(G.vbk & 1) * 0x2000 + (G.hdma_dst & 0x1FFF)] = b;
        G.hdma_src++; G.hdma_dst = (uint16_t)((G.hdma_dst + 1) & 0x1FFF);
    }
}

/* ---- PPU ----------------------------------------------------------- */
static void gb_stat_check(void)
{
    int mode = G.stat & 3, line = 0;
    if ((G.stat & 0x40) && (G.stat & 4)) line = 1;
    if ((G.stat & 0x08) && mode == 0) line = 1;
    if ((G.stat & 0x10) && mode == 1) line = 1;
    if ((G.stat & 0x20) && mode == 2) line = 1;
    if (!(G.lcdc & 0x80)) line = 0;
    if (line && !G.stat_line) G.iflag |= 2;                      /* IRQ on the rising edge of the combined line */
    G.stat_line = (uint8_t)line;
}

static inline void gb_set_mode(int m) { G.stat = (uint8_t)((G.stat & ~3) | m); }

static void gb_lyc_compare(void)
{
    G.stat = (uint8_t)((G.stat & ~4) | (G.ly == G.lyc ? 4 : 0));
    gb_stat_check();
}

/* draws line ly into G.fb and returns how many dots mode 3 lasts */
static int gb_render_line(int ly)
{
    uint8_t *row = G.fb + ly * 160;
    uint8_t bgc[160];
    int extra = 0;
    memset(bgc, 0, sizeof bgc);
    if (G.lcdc & 1) {
        unsigned y = (unsigned)(ly + G.scy) & 255, fy = (y & 7) * 2;
        const uint8_t *map = G.vram + ((G.lcdc & 8) ? 0x1C00 : 0x1800) + (y >> 3) * 32;
        for (int x = 0; x < 160; x++) {
            unsigned px = (unsigned)(x + G.scx) & 255, t = map[px >> 3];
            unsigned addr = (G.lcdc & 0x10) ? t * 16 : (unsigned)(0x1000 + (int8_t)t * 16);
            int bit = 7 - (int)(px & 7);
            bgc[x] = (uint8_t)(((G.vram[addr + fy] >> bit) & 1) | (((G.vram[addr + fy + 1] >> bit) & 1) << 1));
        }
        if ((G.lcdc & 0x20) && ly >= G.wy && G.wx <= 166) {
            int wx0 = (int)G.wx - 7;
            unsigned wfy = (unsigned)(G.win_line & 7) * 2;
            const uint8_t *wmap = G.vram + ((G.lcdc & 0x40) ? 0x1C00 : 0x1800) + (G.win_line >> 3) * 32;
            for (int x = wx0 < 0 ? 0 : wx0; x < 160; x++) {
                unsigned px = (unsigned)(x - wx0), t = wmap[px >> 3];
                unsigned addr = (G.lcdc & 0x10) ? t * 16 : (unsigned)(0x1000 + (int8_t)t * 16);
                int bit = 7 - (int)(px & 7);
                bgc[x] = (uint8_t)(((G.vram[addr + wfy] >> bit) & 1) | (((G.vram[addr + wfy + 1] >> bit) & 1) << 1));
            }
            G.win_line++;
            extra += 6;
        }
        for (int x = 0; x < 160; x++) row[x] = (uint8_t)((G.bgp >> (bgc[x] * 2)) & 3);      /* CGB compat: BG palette 0 */
    } else {
        memset(row, 0, 160);                                     /* BG and window off: blank */
    }
    if (G.lcdc & 2) {
        int h = (G.lcdc & 4) ? 16 : 8, n = 0, idx[10];
        for (int i = 0; i < 40 && n < 10; i++) {
            int sy = G.oam[i * 4] - 16;
            if (ly >= sy && ly < sy + h) idx[n++] = i;           /* at most 10 sprites per line, in OAM order */
        }
        for (int a = 1; a < n; a++) {                            /* priority order: lowest X first, ties by OAM index */
            int v = idx[a], key = G.oam[v * 4 + 1] * 64 + v, b = a - 1;
            while (b >= 0 && G.oam[idx[b] * 4 + 1] * 64 + idx[b] > key) { idx[b + 1] = idx[b]; b--; }
            idx[b + 1] = v;
        }
        uint8_t claimed[160];
        memset(claimed, 0, sizeof claimed);
        for (int k = 0; k < n; k++) {
            int i = idx[k], sy = G.oam[i * 4] - 16, sx = G.oam[i * 4 + 1] - 8;
            unsigned tile = G.oam[i * 4 + 2], attr = G.oam[i * 4 + 3];
            int line = ly - sy;
            if (attr & 0x40) line = h - 1 - line;
            if (h == 16) tile &= 0xFE;
            unsigned addr = tile * 16 + (unsigned)line * 2;
            uint8_t lo = G.vram[addr], hi = G.vram[addr + 1], pal = (attr & 0x10) ? G.obp1 : G.obp0;
            for (int px = 0; px < 8; px++) {
                int x = sx + px;
                if (x < 0 || x >= 160) continue;
                int bit = (attr & 0x20) ? px : 7 - px;
                int c = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!c || claimed[x]) continue;
                claimed[x] = 1;                                  /* the first opaque sprite pixel owns the dot, even if BG hides it */
                if ((attr & 0x80) && bgc[x]) continue;
                row[x] = (uint8_t)(((pal >> (c * 2)) & 3) + (gb_cgb_hw ? 32 + ((attr & 0x10) ? 4 : 0) : 0));
            }
        }
        extra += n * 6;
    }
    return 172 + (G.scx & 7) + extra;
}

/* Game Boy Color rendering: tile attributes from VRAM bank 1, 8 BG + 8 OBJ palettes. The frame buffer holds
   CRAM indices: BG palette*4+colour (0-31), OBJ 32 + palette*4+colour. */
static int gb_render_line_cgb(int ly)
{
    uint8_t *row = G.fb + ly * 160;
    uint8_t bgc[160], bgp[160];
    int extra = 0;
    unsigned y = (unsigned)(ly + G.scy) & 255;
    unsigned mbase = (G.lcdc & 8) ? 0x1C00 : 0x1800;
    for (int x = 0; x < 160; x++) {
        unsigned px = (unsigned)(x + G.scx) & 255, mi = mbase + (y >> 3) * 32 + (px >> 3);
        unsigned t = G.vram[mi], at = G.vram[0x2000 + mi];
        unsigned addr = (G.lcdc & 0x10) ? t * 16 : (unsigned)(0x1000 + (int8_t)t * 16);
        unsigned fy = (at & 0x40) ? 7 - (y & 7) : (y & 7);
        int bit = (at & 0x20) ? (int)(px & 7) : 7 - (int)(px & 7);
        addr += fy * 2 + ((at & 8) ? 0x2000u : 0u);
        int c = ((G.vram[addr] >> bit) & 1) | (((G.vram[addr + 1] >> bit) & 1) << 1);
        bgc[x] = (uint8_t)c; bgp[x] = (uint8_t)(at >> 7);
        row[x] = (uint8_t)((at & 7) * 4 + c);
    }
    if ((G.lcdc & 0x20) && ly >= G.wy && G.wx <= 166) {
        int wx0 = (int)G.wx - 7;
        unsigned wy = G.win_line, wbase = (G.lcdc & 0x40) ? 0x1C00 : 0x1800;
        for (int x = wx0 < 0 ? 0 : wx0; x < 160; x++) {
            unsigned px = (unsigned)(x - wx0), mi = wbase + (wy >> 3) * 32 + (px >> 3);
            unsigned t = G.vram[mi], at = G.vram[0x2000 + mi];
            unsigned addr = (G.lcdc & 0x10) ? t * 16 : (unsigned)(0x1000 + (int8_t)t * 16);
            unsigned fy = (at & 0x40) ? 7 - (wy & 7) : (wy & 7);
            int bit = (at & 0x20) ? (int)(px & 7) : 7 - (int)(px & 7);
            addr += fy * 2 + ((at & 8) ? 0x2000u : 0u);
            int c = ((G.vram[addr] >> bit) & 1) | (((G.vram[addr + 1] >> bit) & 1) << 1);
            bgc[x] = (uint8_t)c; bgp[x] = (uint8_t)(at >> 7);
            row[x] = (uint8_t)((at & 7) * 4 + c);
        }
        G.win_line++;
        extra += 6;
    }
    if (G.lcdc & 2) {
        int h = (G.lcdc & 4) ? 16 : 8, n = 0, idx[10];
        for (int i = 0; i < 40 && n < 10; i++) {
            int sy = G.oam[i * 4] - 16;
            if (ly >= sy && ly < sy + h) idx[n++] = i;
        }
        if (G.opri & 1)                                          /* X-coordinate priority, as on a DMG */
            for (int a = 1; a < n; a++) {
                int v = idx[a], key = G.oam[v * 4 + 1] * 64 + v, b = a - 1;
                while (b >= 0 && G.oam[idx[b] * 4 + 1] * 64 + idx[b] > key) { idx[b + 1] = idx[b]; b--; }
                idx[b + 1] = v;
            }
        uint8_t claimed[160];
        memset(claimed, 0, sizeof claimed);
        for (int k = 0; k < n; k++) {
            int i = idx[k], sy = G.oam[i * 4] - 16, sx = G.oam[i * 4 + 1] - 8;
            unsigned tile = G.oam[i * 4 + 2], attr = G.oam[i * 4 + 3];
            int line = ly - sy;
            if (attr & 0x40) line = h - 1 - line;
            if (h == 16) tile &= 0xFE;
            unsigned addr = tile * 16 + (unsigned)line * 2 + ((attr & 8) ? 0x2000u : 0u);
            uint8_t lo = G.vram[addr], hi = G.vram[addr + 1];
            for (int px = 0; px < 8; px++) {
                int x = sx + px;
                if (x < 0 || x >= 160) continue;
                int bit = (attr & 0x20) ? px : 7 - px;
                int c = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!c || claimed[x]) continue;
                claimed[x] = 1;
                if ((G.lcdc & 1) && bgc[x] && ((attr & 0x80) || bgp[x])) continue;   /* BG wins (LCDC.0 is the master priority bit) */
                row[x] = (uint8_t)(32 + (attr & 7) * 4 + c);
            }
        }
        extra += n * 6;
    }
    return 172 + (G.scx & 7) + extra;
}

static void gb_line_start(void)
{
    if (G.ly < 144) gb_set_mode(2);
    else if (G.ly == 144) { gb_set_mode(1); G.iflag |= 1; frame_ready = 1; gb_pal_snapshot(); }
    gb_lyc_compare();
    gb_joy_poll();
}

static void gb_ppu_dot(void)
{
    if (!(G.lcdc & 0x80)) return;
    int d = ++G.dot;
    if (G.in153) {
        /* rest of line 153 after LY already reads 0: still V-Blank, nothing is drawn */
    } else if (G.ly < 144) {
        if (d == 80) { G.m3len = (gb_cgb_hw && G.cgb_mode) ? gb_render_line_cgb(G.ly) : gb_render_line(G.ly); gb_set_mode(3); gb_stat_check(); }
        else if (d == 80 + G.m3len) { gb_set_mode(0); gb_stat_check(); if (G.hdma_on) G.hdma_pend = 1; }
    } else if (G.ly == 153 && d == 4 && !G.in153) {              /* LY already reads 0 during the last line */
        G.in153 = 1; G.ly = 0; G.win_line = 0;
        gb_lyc_compare();
    }
    if (d == 456) {
        G.dot = 0;
        if (G.in153) G.in153 = 0; else G.ly++;
        gb_line_start();
    }
}

static void gb_lcdc_write(uint8_t v)
{
    uint8_t old = G.lcdc;
    G.lcdc = v;
    if ((old ^ v) & 0x80) {
        if (!(v & 0x80)) {                                       /* LCD off: blank screen, LY = 0, mode 0 */
            G.ly = 0; G.dot = 0; G.in153 = 0; G.win_line = 0;
            G.stat &= (uint8_t)~7;
            memset(G.fb, 0, sizeof G.fb);
            G.stat_line = 0;
            G.hdma_pend = 0;
        } else {                                                 /* LCD on: line 0 starts (4 dots short), no mode 2 on the first line */
            G.ly = 0; G.dot = 4; G.in153 = 0; G.win_line = 0;
            G.m3len = 172;
            gb_set_mode(0);
            gb_lyc_compare();
        }
    }
}

/* ---- memory bus ---------------------------------------------------- */
static uint8_t gb_io_rd(uint16_t a)
{
    switch (a) {
    case 0xFF00: return (uint8_t)(0xC0 | (G.p1sel & 0x30) | gb_p1_lines());
    case 0xFF01: return G.sb;
    case 0xFF02: return (uint8_t)(G.sc | 0x7E);
    case 0xFF04: return (uint8_t)(G.div >> 8);
    case 0xFF05: return G.tima;
    case 0xFF06: return G.tma;
    case 0xFF07: return (uint8_t)(G.tac | 0xF8);
    case 0xFF0F: return (uint8_t)(G.iflag | 0xE0);
    case 0xFF40: return G.lcdc;
    case 0xFF41: return (uint8_t)(0x80 | (G.stat & 0x7F));
    case 0xFF42: return G.scy;
    case 0xFF43: return G.scx;
    case 0xFF44: return G.ly;
    case 0xFF45: return G.lyc;
    case 0xFF46: return G.dma_reg;
    case 0xFF47: return G.bgp;
    case 0xFF48: return G.obp0;
    case 0xFF49: return G.obp1;
    case 0xFF4A: return G.wy;
    case 0xFF4B: return G.wx;
    default: break;
    }
    if (gb_cgb_hw) {
        int mode3 = (G.lcdc & 0x80) && (G.stat & 3) == 3;
        switch (a) {
        case 0xFF4D: return (G.cgb_mode || G.boot_on) ? (uint8_t)(0x7E | G.key1) : 0xFF;
        case 0xFF4F: return (G.cgb_mode || G.boot_on) ? (uint8_t)(0xFE | (G.vbk & 1)) : 0xFF;
        case 0xFF55: return (G.cgb_mode || G.boot_on) ? (uint8_t)(G.hdma_on ? G.hdma_len : (0x80 | G.hdma_len)) : 0xFF;
        case 0xFF56: return (G.cgb_mode || G.boot_on) ? (uint8_t)(0x3E | (G.rp & 0xC1)) : 0xFF;
        case 0xFF68: return (uint8_t)(0x40 | G.bcps);
        case 0xFF69: return mode3 ? 0xFF : G.bgpal[G.bcps & 63];
        case 0xFF6A: return (uint8_t)(0x40 | G.ocps);
        case 0xFF6B: return mode3 ? 0xFF : G.obpal[G.ocps & 63];
        case 0xFF6C: return (uint8_t)(0xFE | (G.opri & 1));
        case 0xFF70: return (G.cgb_mode || G.boot_on) ? (uint8_t)(0xF8 | (G.svbk & 7)) : 0xFF;
        case 0xFF72: case 0xFF73: return G.undoc[a - 0xFF72];
        case 0xFF74: return (G.cgb_mode || G.boot_on) ? G.undoc[2] : 0xFF;
        case 0xFF75: return (uint8_t)(0x8F | (G.undoc[3] & 0x70));
        case 0xFF76: case 0xFF77: return 0x00;
        default: break;
        }
    }
    if (a >= 0xFF10 && a <= 0xFF3F) return gb_apu_read(a);
    return 0xFF;
}

static void gb_io_wr(uint16_t a, uint8_t v)
{
    switch (a) {
    case 0xFF00: G.p1sel = v & 0x30; gb_joy_poll(); return;
    case 0xFF01: G.sb = v; return;
    case 0xFF02: G.sc = v; if ((v & 0x81) == 0x81) G.ser_cnt = 4096; return;   /* internal clock: 8 bits at 8192 Hz */
    case 0xFF04: {
        uint16_t old = G.div;
        G.div = 0;
        if ((G.tac & 4) && (old & gb_tmask[G.tac & 3])) gb_tima_inc();
        return;
    }
    case 0xFF05: G.tima = v; G.tima_rel = 0; return;
    case 0xFF06: G.tma = v; return;
    case 0xFF07: {
        int ob = (G.tac & 4) && (G.div & gb_tmask[G.tac & 3]);
        int nb = (v & 4) && (G.div & gb_tmask[v & 3]);
        G.tac = v & 7;
        if (ob && !nb) gb_tima_inc();
        return;
    }
    case 0xFF0F: G.iflag = v & 0x1F; return;
    case 0xFF40: gb_lcdc_write(v); return;
    case 0xFF41: G.stat = (uint8_t)((G.stat & 0x07) | (v & 0x78)); gb_stat_check(); return;
    case 0xFF42: G.scy = v; return;
    case 0xFF43: G.scx = v; return;
    case 0xFF44: return;
    case 0xFF45: G.lyc = v; if (G.lcdc & 0x80) gb_lyc_compare(); return;
    case 0xFF46: G.dma_reg = v; G.dma_src = (uint16_t)(v << 8); G.dma_pos = 0; G.dma_delay = 1; G.dma_on = 1; return;
    case 0xFF47: G.bgp = v; return;
    case 0xFF48: G.obp0 = v; return;
    case 0xFF49: G.obp1 = v; return;
    case 0xFF4A: G.wy = v; return;
    case 0xFF4B: G.wx = v; return;
    case 0xFF50: if (v & 1) G.boot_on = 0; return;
    default: break;
    }
    if (gb_cgb_hw) {
        int mode3 = (G.lcdc & 0x80) && (G.stat & 3) == 3;
        switch (a) {
        case 0xFF4C: if (G.boot_on) G.cgb_mode = (v & 4) ? 0 : 1; return;       /* KEY0, written by the boot ROM: 04 = DMG compatibility mode */
        case 0xFF4D: if (G.cgb_mode || G.boot_on) G.key1 = (uint8_t)((G.key1 & 0x80) | (v & 1)); return;
        case 0xFF4F: if (G.cgb_mode || G.boot_on) G.vbk = v & 1; return;
        case 0xFF51: if (G.cgb_mode || G.boot_on) G.hdma_src = (uint16_t)((v << 8) | (G.hdma_src & 0xFF)); return;
        case 0xFF52: if (G.cgb_mode || G.boot_on) G.hdma_src = (uint16_t)((G.hdma_src & 0xFF00) | (v & 0xF0)); return;
        case 0xFF53: if (G.cgb_mode || G.boot_on) G.hdma_dst = (uint16_t)(((v & 0x1F) << 8) | (G.hdma_dst & 0xFF)); return;
        case 0xFF54: if (G.cgb_mode || G.boot_on) G.hdma_dst = (uint16_t)((G.hdma_dst & 0x1F00) | (v & 0xF0)); return;
        case 0xFF55:
            if (!(G.cgb_mode || G.boot_on)) return;
            if (G.hdma_on && !(v & 0x80)) { G.hdma_on = 0; G.hdma_pend = 0; return; }      /* stop an H-Blank transfer */
            G.hdma_len = v & 0x7F;
            if (v & 0x80) {                                                                 /* H-Blank DMA: one block per H-Blank */
                G.hdma_on = 1;
                if (!(G.lcdc & 0x80) || (G.stat & 3) == 0) G.hdma_pend = 1;
            } else G.gdma_left = (uint16_t)(G.hdma_len + 1);                                /* general purpose DMA: now */
            return;
        case 0xFF56: if (G.cgb_mode || G.boot_on) G.rp = v; return;
        case 0xFF68: G.bcps = v & 0xBF; return;
        case 0xFF69:
            if (!mode3) G.bgpal[G.bcps & 63] = v;
            if (G.bcps & 0x80) G.bcps = (uint8_t)(0x80 | ((G.bcps + 1) & 63));
            return;
        case 0xFF6A: G.ocps = v & 0xBF; return;
        case 0xFF6B:
            if (!mode3) G.obpal[G.ocps & 63] = v;
            if (G.ocps & 0x80) G.ocps = (uint8_t)(0x80 | ((G.ocps + 1) & 63));
            return;
        case 0xFF6C: if (G.boot_on) G.opri = v & 1; return;
        case 0xFF70: if (G.cgb_mode || G.boot_on) G.svbk = v & 7; return;
        case 0xFF72: case 0xFF73: G.undoc[a - 0xFF72] = v; return;
        case 0xFF74: if (G.cgb_mode || G.boot_on) G.undoc[2] = v; return;
        case 0xFF75: G.undoc[3] = v & 0x70; return;
        default: break;
        }
    }
    if (a >= 0xFF10 && a <= 0xFF3F) gb_apu_write(a, v);
}

/* what the CPU would read, ignoring PPU/DMA access restrictions (also used by the monitor and OAM DMA) */
static uint8_t gb_rd_raw(uint16_t a)
{
    if (a < 0x8000) {
        if (G.boot_on && (a < 0x100 || (gb_bios_size == 2304 && a >= 0x200 && a < 0x900))) return gb_bios[a];
        return gb_cart_rd(a);
    }
    if (a < 0xA000) return G.vram[(size_t)(G.vbk & 1) * 0x2000 + (a & 0x1FFF)];
    if (a < 0xC000) return gb_ram_rd(a);
    if (a < 0xFE00) return G.wram[gb_wram_idx(a)];                   /* WRAM + echo */
    if (a < 0xFEA0) return G.oam[a - 0xFE00];
    if (a < 0xFF00) return 0x00;
    if (a < 0xFF80) return gb_io_rd(a);
    if (a < 0xFFFF) return G.hram[a & 0x7F];
    return G.ie;
}

static void gb_wr_raw(uint16_t a, uint8_t v)
{
    if (a < 0x8000) gb_cart_wr(a, v);
    else if (a < 0xA000) G.vram[(size_t)(G.vbk & 1) * 0x2000 + (a & 0x1FFF)] = v;
    else if (a < 0xC000) gb_ram_wr(a, v);
    else if (a < 0xFE00) G.wram[gb_wram_idx(a)] = v;
    else if (a < 0xFEA0) G.oam[a - 0xFE00] = v;
    else if (a < 0xFF00) { }
    else if (a < 0xFF80) gb_io_wr(a, v);
    else if (a < 0xFFFF) G.hram[a & 0x7F] = v;
    else G.ie = v;
}

static void gb_tick(void)                                        /* one M-cycle: 4 T-cycles */
{
    G.cycles += 4;
    if (G.tima_rel) {
        G.tima_rel = (int8_t)(G.tima_rel - 4);
        if (G.tima_rel <= 0) { G.tima_rel = 0; G.tima = G.tma; G.iflag |= 4; }
    }
    uint16_t old = G.div;
    G.div = (uint16_t)(old + 4);
    if ((G.tac & 4) && (old & gb_tmask[G.tac & 3]) && !(G.div & gb_tmask[G.tac & 3])) gb_tima_inc();
    if (G.ser_cnt > 0 && (G.ser_cnt -= 4) <= 0) { G.ser_cnt = 0; G.sb = 0xFF; G.sc &= 0x7F; G.iflag |= 8; }
    if (G.dma_on) {
        if (G.dma_delay) G.dma_delay--;
        else {
            uint16_t s = (uint16_t)(G.dma_src + G.dma_pos);
            G.oam[G.dma_pos] = gb_rd_raw(s >= 0xE000 ? (uint16_t)(s - 0x2000) : s);
            if (++G.dma_pos == 160) G.dma_on = 0;
        }
    }
    if (G.key1 & 0x80) {                                         /* CGB double speed: the CPU runs twice as fast, PPU/APU/RTC keep their clock */
        gb_ppu_dot(); gb_ppu_dot();
        if ((G.clk_odd ^= 1) == 0) gb_apu_step();
        if (gb_has_rtc && (G.rtc_cyc += 2) >= 4194304) { G.rtc_cyc -= 4194304; gb_rtc_second(); }
        return;
    }
    gb_ppu_dot(); gb_ppu_dot(); gb_ppu_dot(); gb_ppu_dot();
    gb_apu_step();
    if (gb_has_rtc && (G.rtc_cyc += 4) >= 4194304) { G.rtc_cyc -= 4194304; gb_rtc_second(); }
}

static uint8_t gb_rd(uint16_t a)
{
    gb_tick();
    if (G.lcdc & 0x80) {
        int mode = G.stat & 3;
        if (a >= 0x8000 && a < 0xA000 && mode == 3) return 0xFF;
        if (a >= 0xFE00 && a < 0xFEA0 && (mode >= 2 || G.dma_on)) return 0xFF;
    } else if (a >= 0xFE00 && a < 0xFEA0 && G.dma_on) return 0xFF;
    return gb_rd_raw(a);
}

static void gb_wr(uint16_t a, uint8_t v)
{
    gb_tick();
    if (G.lcdc & 0x80) {
        int mode = G.stat & 3;
        if (a >= 0x8000 && a < 0xA000 && mode == 3) return;
        if (a >= 0xFE00 && a < 0xFEA0 && (mode >= 2 || G.dma_on)) return;
    } else if (a >= 0xFE00 && a < 0xFEA0 && G.dma_on) return;
    gb_wr_raw(a, v);
}

/* ---- CPU ----------------------------------------------------------- */
static inline uint8_t gb_fetch(void)
{
    uint8_t v = gb_rd(G.pc);
    if (G.halt_bug) G.halt_bug = 0; else G.pc++;
    return v;
}
static inline uint16_t gb_fetch16(void) { uint8_t lo = gb_fetch(); return (uint16_t)(lo | (gb_fetch() << 8)); }
static inline uint16_t gb_hl(void) { return (uint16_t)((G.r[4] << 8) | G.r[5]); }
static inline void gb_set_hl(uint16_t v) { G.r[4] = (uint8_t)(v >> 8); G.r[5] = (uint8_t)v; }
static inline uint16_t gb_af(void) { return (uint16_t)((G.r[7] << 8) | (G.f & 0xF0)); }

static uint16_t gb_rp(int i)
{
    switch (i) {
    case 0: return (uint16_t)((G.r[0] << 8) | G.r[1]);
    case 1: return (uint16_t)((G.r[2] << 8) | G.r[3]);
    case 2: return gb_hl();
    default: return G.sp;
    }
}
static void gb_set_rp(int i, uint16_t v)
{
    switch (i) {
    case 0: G.r[0] = (uint8_t)(v >> 8); G.r[1] = (uint8_t)v; break;
    case 1: G.r[2] = (uint8_t)(v >> 8); G.r[3] = (uint8_t)v; break;
    case 2: gb_set_hl(v); break;
    default: G.sp = v; break;
    }
}
static inline uint8_t gb_get_r(int i) { return i == 6 ? gb_rd(gb_hl()) : G.r[i]; }
static inline void gb_set_r(int i, uint8_t v) { if (i == 6) gb_wr(gb_hl(), v); else G.r[i] = v; }

static void gb_push(uint16_t v)
{
    G.sp--; gb_wr(G.sp, (uint8_t)(v >> 8));
    G.sp--; gb_wr(G.sp, (uint8_t)v);
}
static uint16_t gb_pop(void)
{
    uint8_t lo = gb_rd(G.sp++);
    return (uint16_t)(lo | (gb_rd(G.sp++) << 8));
}

static int gb_cc(int c)
{
    switch (c) {
    case 0: return !(G.f & GBF_Z);
    case 1: return (G.f & GBF_Z) != 0;
    case 2: return !(G.f & GBF_C);
    default: return (G.f & GBF_C) != 0;
    }
}

static void gb_alu(int op, uint8_t v)
{
    unsigned a = G.r[7], c = (G.f & GBF_C) ? 1 : 0, res;
    switch (op) {
    case 0: case 1: {                                                  /* ADD, ADC */
        unsigned cin = op ? c : 0;
        res = a + v + cin;
        G.f = (uint8_t)(((res & 0xFF) == 0 ? GBF_Z : 0) | (((a & 0xF) + (v & 0xF) + cin) > 0xF ? GBF_H : 0) | (res > 0xFF ? GBF_C : 0));
        G.r[7] = (uint8_t)res;
        break;
    }
    case 2: case 3: case 7: {                                          /* SUB, SBC, CP */
        unsigned cin = op == 3 ? c : 0;
        res = a - v - cin;
        G.f = (uint8_t)(GBF_N | ((res & 0xFF) == 0 ? GBF_Z : 0) | ((a & 0xF) < ((v & 0xF) + cin) ? GBF_H : 0) | (a < (unsigned)v + cin ? GBF_C : 0));
        if (op != 7) G.r[7] = (uint8_t)res;
        break;
    }
    case 4: G.r[7] = (uint8_t)(a & v); G.f = (uint8_t)(G.r[7] ? GBF_H : (GBF_Z | GBF_H)); break;
    case 5: G.r[7] = (uint8_t)(a ^ v); G.f = G.r[7] ? 0 : GBF_Z; break;
    default: G.r[7] = (uint8_t)(a | v); G.f = G.r[7] ? 0 : GBF_Z; break;
    }
}

static uint8_t gb_inc8(uint8_t v)
{
    uint8_t r = (uint8_t)(v + 1);
    G.f = (uint8_t)((G.f & GBF_C) | (r == 0 ? GBF_Z : 0) | ((v & 0xF) == 0xF ? GBF_H : 0));
    return r;
}
static uint8_t gb_dec8(uint8_t v)
{
    uint8_t r = (uint8_t)(v - 1);
    G.f = (uint8_t)((G.f & GBF_C) | GBF_N | (r == 0 ? GBF_Z : 0) | ((v & 0xF) == 0 ? GBF_H : 0));
    return r;
}

static void gb_daa(void)
{
    unsigned a = G.r[7], f = G.f, c = f & GBF_C;
    if (!(f & GBF_N)) {
        if (c || a > 0x99) { a += 0x60; c = GBF_C; }
        if ((f & GBF_H) || (a & 0xF) > 9) a += 6;
    } else {
        if (c) a -= 0x60;
        if (f & GBF_H) a -= 6;
    }
    G.r[7] = (uint8_t)a;
    G.f = (uint8_t)((f & GBF_N) | c | ((a & 0xFF) == 0 ? GBF_Z : 0));
}

static void gb_exec_cb(void)
{
    uint8_t cb = gb_fetch();
    int r = cb & 7, b = (cb >> 3) & 7;
    uint8_t v = gb_get_r(r), res = v;
    switch (cb >> 6) {
    case 0: {
        unsigned c = (G.f & GBF_C) ? 1 : 0, out;
        switch (b) {
        case 0: out = v >> 7; res = (uint8_t)((v << 1) | out); break;               /* RLC */
        case 1: out = v & 1; res = (uint8_t)((v >> 1) | (out << 7)); break;         /* RRC */
        case 2: out = v >> 7; res = (uint8_t)((v << 1) | c); break;                 /* RL */
        case 3: out = v & 1; res = (uint8_t)((v >> 1) | (c << 7)); break;           /* RR */
        case 4: out = v >> 7; res = (uint8_t)(v << 1); break;                       /* SLA */
        case 5: out = v & 1; res = (uint8_t)((v >> 1) | (v & 0x80)); break;         /* SRA */
        case 6: out = 0; res = (uint8_t)((v << 4) | (v >> 4)); break;               /* SWAP */
        default: out = v & 1; res = (uint8_t)(v >> 1); break;                       /* SRL */
        }
        G.f = (uint8_t)((res == 0 ? GBF_Z : 0) | (out ? GBF_C : 0));
        gb_set_r(r, res);
        break;
    }
    case 1:                                                                          /* BIT */
        G.f = (uint8_t)((G.f & GBF_C) | GBF_H | ((v & (1 << b)) ? 0 : GBF_Z));
        break;
    case 2: gb_set_r(r, (uint8_t)(v & ~(1 << b))); break;                            /* RES */
    default: gb_set_r(r, (uint8_t)(v | (1 << b))); break;                            /* SET */
    }
}

static void gb_exec(void)
{
    uint8_t op = gb_fetch();
    switch (op >> 6) {
    case 1:
        if (op == 0x76) {                                              /* HALT */
            if (!G.ime && (G.ie & G.iflag & 0x1F)) G.halt_bug = 1;     /* pending interrupt with IME=0: next byte read twice */
            else G.halted = 1;
        } else gb_set_r((op >> 3) & 7, gb_get_r(op & 7));
        return;
    case 2: gb_alu((op >> 3) & 7, gb_get_r(op & 7)); return;
    case 0:
        switch (op & 7) {
        case 0:
            switch (op >> 3) {
            case 0: return;                                            /* NOP */
            case 1: { uint16_t a = gb_fetch16(); gb_wr(a, (uint8_t)G.sp); gb_wr((uint16_t)(a + 1), (uint8_t)(G.sp >> 8)); return; }
            case 2:                                                    /* STOP */
                gb_fetch();
                if (gb_cgb_hw && G.cgb_mode && (G.key1 & 1)) {            /* CGB speed switch */
                    G.key1 = (uint8_t)((G.key1 ^ 0x80) & 0x80);
                    G.div = 0;
                    for (int i = 0; i < 2050; i++) gb_tick();
                    return;
                }
                G.stopped = 1; G.div = 0; return;
            case 3: { int8_t e = (int8_t)gb_fetch(); G.pc = (uint16_t)(G.pc + e); gb_tick(); return; }
            default: { int8_t e = (int8_t)gb_fetch(); if (gb_cc((op >> 3) & 3)) { G.pc = (uint16_t)(G.pc + e); gb_tick(); } return; }
            }
        case 1:
            if (op & 8) {                                              /* ADD HL,rr */
                unsigned hl = gb_hl(), v = gb_rp((op >> 4) & 3), r = hl + v;
                G.f = (uint8_t)((G.f & GBF_Z) | (((hl & 0xFFF) + (v & 0xFFF)) > 0xFFF ? GBF_H : 0) | (r > 0xFFFF ? GBF_C : 0));
                gb_set_hl((uint16_t)r);
                gb_tick();
            } else gb_set_rp((op >> 4) & 3, gb_fetch16());
            return;
        case 2: {
            int p = (op >> 4) & 3;
            uint16_t a = p == 0 ? gb_rp(0) : p == 1 ? gb_rp(1) : gb_hl();
            if (op & 8) G.r[7] = gb_rd(a); else gb_wr(a, G.r[7]);
            if (p == 2) gb_set_hl((uint16_t)(a + 1));
            else if (p == 3) gb_set_hl((uint16_t)(a - 1));
            return;
        }
        case 3: {
            int p = (op >> 4) & 3;
            gb_set_rp(p, (uint16_t)(gb_rp(p) + ((op & 8) ? -1 : 1)));
            gb_tick();
            return;
        }
        case 4: { int r = (op >> 3) & 7; gb_set_r(r, gb_inc8(gb_get_r(r))); return; }
        case 5: { int r = (op >> 3) & 7; gb_set_r(r, gb_dec8(gb_get_r(r))); return; }
        case 6: { int r = (op >> 3) & 7; gb_set_r(r, gb_fetch()); return; }
        default:
            switch (op >> 3) {
            case 0: { unsigned o = G.r[7] >> 7; G.r[7] = (uint8_t)((G.r[7] << 1) | o); G.f = o ? GBF_C : 0; return; }          /* RLCA */
            case 1: { unsigned o = G.r[7] & 1; G.r[7] = (uint8_t)((G.r[7] >> 1) | (o << 7)); G.f = o ? GBF_C : 0; return; }   /* RRCA */
            case 2: { unsigned o = G.r[7] >> 7, c = (G.f & GBF_C) ? 1 : 0; G.r[7] = (uint8_t)((G.r[7] << 1) | c); G.f = o ? GBF_C : 0; return; }  /* RLA */
            case 3: { unsigned o = G.r[7] & 1, c = (G.f & GBF_C) ? 1 : 0; G.r[7] = (uint8_t)((G.r[7] >> 1) | (c << 7)); G.f = o ? GBF_C : 0; return; } /* RRA */
            case 4: gb_daa(); return;
            case 5: G.r[7] = (uint8_t)~G.r[7]; G.f |= GBF_N | GBF_H; return;                                                 /* CPL */
            case 6: G.f = (uint8_t)((G.f & GBF_Z) | GBF_C); return;                                                           /* SCF */
            default: G.f = (uint8_t)((G.f & GBF_Z) | ((G.f & GBF_C) ? 0 : GBF_C)); return;                                   /* CCF */
            }
        }
    default: break;
    }
    switch (op) {                                                      /* $C0-$FF */
    case 0xC0: case 0xC8: case 0xD0: case 0xD8:                        /* RET cc */
        gb_tick();
        if (gb_cc((op >> 3) & 3)) { G.pc = gb_pop(); gb_tick(); }
        return;
    case 0xC1: case 0xD1: case 0xE1: gb_set_rp((op >> 4) & 3, gb_pop()); return;
    case 0xF1: { uint16_t v = gb_pop(); G.r[7] = (uint8_t)(v >> 8); G.f = (uint8_t)(v & 0xF0); return; }
    case 0xC5: case 0xD5: case 0xE5: gb_tick(); gb_push(gb_rp((op >> 4) & 3)); return;
    case 0xF5: gb_tick(); gb_push(gb_af()); return;
    case 0xC2: case 0xCA: case 0xD2: case 0xDA: { uint16_t a = gb_fetch16(); if (gb_cc((op >> 3) & 3)) { G.pc = a; gb_tick(); } return; }
    case 0xC3: { uint16_t a = gb_fetch16(); G.pc = a; gb_tick(); return; }
    case 0xC4: case 0xCC: case 0xD4: case 0xDC: { uint16_t a = gb_fetch16(); if (gb_cc((op >> 3) & 3)) { gb_tick(); gb_push(G.pc); G.pc = a; } return; }
    case 0xCD: { uint16_t a = gb_fetch16(); gb_tick(); gb_push(G.pc); G.pc = a; return; }
    case 0xC9: G.pc = gb_pop(); gb_tick(); return;
    case 0xD9: G.pc = gb_pop(); gb_tick(); G.ime = 1; return;
    case 0xC7: case 0xCF: case 0xD7: case 0xDF: case 0xE7: case 0xEF: case 0xF7: case 0xFF:
        gb_tick(); gb_push(G.pc); G.pc = (uint16_t)(op & 0x38); return;
    case 0xC6: case 0xCE: case 0xD6: case 0xDE: case 0xE6: case 0xEE: case 0xF6: case 0xFE:
        gb_alu((op >> 3) & 7, gb_fetch()); return;
    case 0xCB: gb_exec_cb(); return;
    case 0xE0: { uint8_t n = gb_fetch(); gb_wr((uint16_t)(0xFF00 + n), G.r[7]); return; }
    case 0xF0: { uint8_t n = gb_fetch(); G.r[7] = gb_rd((uint16_t)(0xFF00 + n)); return; }
    case 0xE2: gb_wr((uint16_t)(0xFF00 + G.r[1]), G.r[7]); return;
    case 0xF2: G.r[7] = gb_rd((uint16_t)(0xFF00 + G.r[1])); return;
    case 0xEA: { uint16_t a = gb_fetch16(); gb_wr(a, G.r[7]); return; }
    case 0xFA: { uint16_t a = gb_fetch16(); G.r[7] = gb_rd(a); return; }
    case 0xE8: case 0xF8: {
        int8_t e = (int8_t)gb_fetch();
        unsigned u = (uint8_t)e, sp = G.sp;
        G.f = (uint8_t)((((sp & 0xF) + (u & 0xF)) > 0xF ? GBF_H : 0) | (((sp & 0xFF) + u) > 0xFF ? GBF_C : 0));
        uint16_t r = (uint16_t)(sp + e);
        gb_tick();
        if (op == 0xE8) { gb_tick(); G.sp = r; } else gb_set_hl(r);
        return;
    }
    case 0xE9: G.pc = gb_hl(); return;
    case 0xF9: G.sp = gb_hl(); gb_tick(); return;
    case 0xF3: G.ime = 0; G.ime_pend = 0; return;
    case 0xFB: G.ime_pend = 2; return;
    default: G.locked = 1; return;                                     /* illegal opcode: the CPU hangs */
    }
}

static void gb_cpu_step(void)
{
    if (G.locked) { gb_tick(); return; }
    if (G.gdma_left || G.hdma_pend) {                                     /* CGB DMA halts the CPU while it copies 16-byte blocks */
        int blocks = G.gdma_left ? G.gdma_left : 1;
        G.gdma_left = 0; G.hdma_pend = 0;
        while (blocks--) {
            gb_hdma_block();
            for (int i = 0; i < ((G.key1 & 0x80) ? 16 : 8); i++) gb_tick();
            if (G.hdma_len == 0) { G.hdma_len = 0x7F; G.hdma_on = 0; break; }
            G.hdma_len--;
        }
        return;
    }
    uint8_t pend = G.ie & G.iflag & 0x1F;
    if (G.stopped) {
        if (!pad_cur(0)) { gb_tick(); return; }
        G.stopped = 0;
    }
    if (G.halted) {
        if (!pend) { gb_tick(); return; }
        G.halted = 0;
    }
    if (G.ime && pend) {
        int i = 0;
        while (!(pend & (1 << i))) i++;
        G.ime = 0;
        gb_tick(); gb_tick();
        uint16_t pc = G.pc;
        G.sp--; gb_wr(G.sp, (uint8_t)(pc >> 8));
        G.sp--; gb_wr(G.sp, (uint8_t)pc);
        G.iflag &= (uint8_t)~(1 << i);
        G.pc = (uint16_t)(0x40 + i * 8);
        gb_tick();
        return;
    }
    gb_exec();
    if (G.ime_pend && --G.ime_pend == 0) G.ime = 1;                    /* EI takes effect after the next instruction */
}

static void gb_frame(void)
{
    frame_ready = 0;
    uint64_t start = G.cycles;
    while (!frame_ready && G.cycles - start < (uint64_t)GB_FRAME_CYC * ((G.key1 & 0x80) ? 2 : 1)) gb_cpu_step();
    G.frame++;
}

/* power-on / reset: everything is cleared, the boot ROM is mapped over $0000-$00FF and starts at $0000 */
static void gb_power(void)
{
    memset(&G, 0, sizeof G);
    G.boot_on = 1;
    G.cgb_hw = (uint8_t)gb_cgb_hw;
    G.cgb_mode = (uint8_t)gb_cgb_hw;                 /* the CGB boot ROM runs in CGB mode and switches to compatibility mode for DMG cartridges */
    G.hdma_len = 0x7F;
    G.ram_en = gb_mbc == 0;
    G.rom_bank = 1;
    G.p1sel = 0x30;
    G.p1_last = 0x0F;
    frame_ready = 0;
}

/* ------------------------------------------------------------------ */
/* Battery-backed cartridge RAM ($6000-$7FFF) -> <rom>.sav              */
/* ------------------------------------------------------------------ */
static int sram_enabled;
static char sram_path[2200];
static uint8_t sram_last[131072];
static uint8_t *sram_ptr;
static size_t sram_size;
static uint64_t sram_check_ns, sram_writes;

static void sram_flush(void)
{
    if (!sram_enabled || !memcmp(sram_ptr, sram_last, sram_size)) return;
    char tmp[2210];
    snprintf(tmp, sizeof tmp, "%s.tmp", sram_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) { logmsg("cannot write battery RAM to '%s': %s", sram_path, strerror(errno)); sram_enabled = 0; return; }
    int ok = fwrite(sram_ptr, 1, sram_size, f) == sram_size;
    ok = (fclose(f) == 0) && ok;
    if (!ok || rename(tmp, sram_path)) { unlink(tmp); logmsg("write error on '%s'", sram_path); return; }
    memcpy(sram_last, sram_ptr, sram_size);
    sram_writes++;
}

static void sram_tick(uint64_t now)
{
    if (now - sram_check_ns < 2000000000ull) return;
    sram_check_ns = now;
    sram_flush();
}



static const uint8_t ga_logo_sig[12] = {0x24, 0xFF, 0xAE, 0x51, 0x69, 0x9A, 0xA2, 0x21, 0x3D, 0x84, 0x82, 0x0A};

/* ---- cartridge ----------------------------------------------------- */
static void ga_load_rom(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open ROM '%s': %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0xC0) die("'%s' is too small to be a Game Boy Advance ROM", path);
    if (sz > (32 << 20)) die("'%s': Game Boy Advance ROMs larger than 32 MiB are not supported", path);
    ga_rom_cap = 1;
    while (ga_rom_cap < (size_t)sz) ga_rom_cap <<= 1;
    ga_rom = malloc(ga_rom_cap);
    memset(ga_rom, 0xFF, ga_rom_cap);
    if (fread(ga_rom, 1, (size_t)sz, f) != (size_t)sz) die("read error on '%s'", path);
    fclose(f);
    ga_rom_size = (size_t)sz;
    rom_crc = crc32_update(0, ga_rom, (size_t)sz);
    snprintf(rom_path, sizeof rom_path, "%s", path);
    ga_save_type = 0;
    static const struct { const char *tag; int type; } tags[] = {
        {"EEPROM_V", 4}, {"SRAM_V", 1}, {"SRAM_F_V", 1}, {"FLASH1M_V", 3}, {"FLASH512_V", 2}, {"FLASH_V", 2}};
    for (size_t i = 0; i + 8 < ga_rom_size; i += 4)
        for (size_t t = 0; t < sizeof tags / sizeof *tags; t++) {
            size_t l = strlen(tags[t].tag);
            if (i + l < ga_rom_size && !memcmp(ga_rom + i, tags[t].tag, l)) { ga_save_type = tags[t].type; goto found; }
        }
found:;
    hdr_battery = ga_save_type != 0;                    /* cartridges with SRAM / Flash / EEPROM keep a <rom>.sav file */
    uint8_t chk = 0;
    for (int i = 0xA0; i <= 0xBC; i++) chk = (uint8_t)(chk - ga_rom[i]);
    chk = (uint8_t)(chk - 0x19);
    char title[13], code[5];
    memcpy(title, ga_rom + 0xA0, 12); title[12] = 0;
    memcpy(code, ga_rom + 0xAC, 4); code[4] = 0;
    for (char *p = title; *p; p++) if (*p < 32 || *p > 126) *p = '?';
    logmsg("%s: \"%s\" (%s), ROM %zu KiB, save: %s%s", path, title, code, ga_rom_size / 1024, ga_save_names[ga_save_type],
           (!memcmp(ga_rom + 4, ga_logo_sig, 12) && chk == ga_rom[0xBD]) ? "" : "  [warning: logo/header checksum is wrong, the boot ROM will lock up]");
}

static void ga_load_bios(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("-bios: cannot open '%s': %s", path, strerror(errno));
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz != 16384) die("-bios: '%s' is %ld bytes; the Game Boy Advance BIOS must be exactly 16384 bytes", path, sz);
    if (fread(ga_bios, 1, 16384, f) != 16384) die("-bios: read error on '%s'", path);
    fclose(f);
    ga_bios_crc = crc32_update(0, ga_bios, 16384);
    snprintf(ga_bios_path, sizeof ga_bios_path, "%s", path);
    ga_bios_loaded = 1;
    logmsg("BIOS %s: %s, crc32 %08x", path,
           ga_bios_crc == 0x81977335 ? "Game Boy Advance BIOS (AGB, retail)" : ga_bios_crc == 0xA6D6DFD4 ? "Game Boy Advance BIOS (alternate dump)"
                                                                                                         : "unrecognised GBA BIOS",
           ga_bios_crc);
}

/* ---- wait states ---------------------------------------------------- */
static uint8_t ga_wn[16][3], ga_ws[16][3];       /* [region][8/16/32 bit]: cycles for a non-sequential / sequential access */

static void ga_build_waits(void)
{
    static const int nw[4] = {4, 3, 2, 8};
    int w0n = nw[(GA.waitcnt >> 2) & 3], w0s = (GA.waitcnt & 0x10) ? 1 : 2;
    int w1n = nw[(GA.waitcnt >> 5) & 3], w1s = (GA.waitcnt & 0x80) ? 1 : 4;
    int w2n = nw[(GA.waitcnt >> 8) & 3], w2s = (GA.waitcnt & 0x400) ? 1 : 8;
    int sr = nw[GA.waitcnt & 3];
    for (int r = 0; r < 16; r++) {
        int n16 = 1, s16 = 1, n32 = 1, s32 = 1;
        switch (r) {
        case 2: n16 = s16 = 3; n32 = s32 = 6; break;
        case 5: case 6: n32 = s32 = 2; break;
        case 8: case 9: n16 = 1 + w0n; s16 = 1 + w0s; break;
        case 10: case 11: n16 = 1 + w1n; s16 = 1 + w1s; break;
        case 12: case 13: n16 = 1 + w2n; s16 = 1 + w2s; break;
        case 14: case 15: n16 = s16 = n32 = s32 = 1 + sr; break;
        default: break;
        }
        if (r >= 8 && r <= 13) { n32 = n16 + s16; s32 = s16 * 2; }
        ga_wn[r][0] = ga_wn[r][1] = (uint8_t)n16; ga_ws[r][0] = ga_ws[r][1] = (uint8_t)s16;
        ga_wn[r][2] = (uint8_t)n32; ga_ws[r][2] = (uint8_t)s32;
    }
}

static inline void ga_cost(uint32_t a, int sz, int seq)      /* sz: 0 = 8 bit, 1 = 16, 2 = 32 */
{
    unsigned r = (a >> 24) & 15;
    GA.icyc += seq ? ga_ws[r][sz] : ga_wn[r][sz];
}

/* ---- flash / EEPROM -------------------------------------------------- */
static uint8_t ga_flash_rd(uint32_t a)
{
    a &= 0xFFFF;
    if (GA.fl_id_mode) {
        if (a == 0) return ga_save_type == 3 ? 0x62 : 0xBF;
        if (a == 1) return ga_save_type == 3 ? 0x13 : 0xD4;
    }
    return GA.save[((size_t)(ga_save_type == 3 ? GA.fl_bank : 0) << 16) | a];
}

static void ga_flash_wr(uint32_t a, uint8_t v)
{
    a &= 0xFFFF;
    size_t base = (size_t)(ga_save_type == 3 ? GA.fl_bank : 0) << 16;
    if (GA.fl_write) { GA.save[base | a] &= v; GA.fl_write = 0; return; }
    if (GA.fl_bank == 0xFE) { GA.fl_bank = 0; }
    if (GA.fl_cmd_mode == 3 && a == 0 && GA.fl_erase == 0xB0) { GA.fl_bank = v & 1; GA.fl_erase = 0; GA.fl_cmd_mode = 0; GA.fl_state = 0; return; }
    switch (GA.fl_state) {
    case 0: if (a == 0x5555 && v == 0xAA) GA.fl_state = 1; return;
    case 1: GA.fl_state = (a == 0x2AAA && v == 0x55) ? 2 : 0; return;
    default: break;
    }
    GA.fl_state = 0;
    if (a == 0x5555) {
        switch (v) {
        case 0x90: GA.fl_id_mode = 1; return;
        case 0xF0: GA.fl_id_mode = 0; return;
        case 0x80: GA.fl_cmd_mode = 1; return;
        case 0xA0: GA.fl_write = 1; return;
        case 0xB0: GA.fl_erase = 0xB0; GA.fl_cmd_mode = 3; return;
        case 0x10: if (GA.fl_cmd_mode == 1) memset(GA.save, 0xFF, ga_save_type == 3 ? 131072 : 65536); GA.fl_cmd_mode = 0; return;
        default: return;
        }
    }
    if (v == 0x30 && GA.fl_cmd_mode == 1) { memset(GA.save + base + (a & 0xF000), 0xFF, 4096); GA.fl_cmd_mode = 0; return; }
}

/* EEPROM: serial protocol driven through DMA3, one bit per halfword */
static uint32_t ga_ee_rd_bits(void)
{
    if (GA.ee_state == 3) {                                 /* reading the answer: 4 junk bits, then 64 data bits */
        uint32_t bit = 1;
        if (GA.ee_read_pos >= 4) {
            unsigned p = (unsigned)(GA.ee_read_pos - 4);
            bit = (GA.save[((size_t)GA.ee_addr * 8 + (p >> 3)) & 8191] >> (7 - (p & 7))) & 1;
        } else bit = 0;
        if (++GA.ee_read_pos >= 68) { GA.ee_state = 0; GA.ee_nbits = 0; }
        return bit;
    }
    return 1;                                                /* ready */
}

static void ga_ee_wr_bit(uint32_t bit)
{
    if (GA.ee_nbits < 128) GA.ee_bitbuf[GA.ee_nbits] = (uint8_t)(bit & 1);
    GA.ee_nbits++;
}

static void ga_ee_dma_end(int dir_write)                       /* called when a DMA to the EEPROM finished */
{
    (void)dir_write;
    int n = GA.ee_nbits;
    if (n < 2 || GA.ee_bitbuf[0] != 1) { GA.ee_nbits = 0; return; }
    int abits = (n == 9 || n == 73) ? 6 : (n == 17 || n == 81) ? 14 : 0;
    if (!abits) { GA.ee_nbits = 0; return; }
    GA.ee_size_bits = abits;
    uint32_t addr = 0;
    for (int i = 0; i < abits; i++) addr = (addr << 1) | GA.ee_bitbuf[2 + i];
    if (abits == 6) addr &= 63;
    addr &= (abits == 6) ? 63 : 1023;
    if (GA.ee_bitbuf[1] == 1) {                              /* read request: "11" + address + 0 */
        GA.ee_addr = addr; GA.ee_state = 3; GA.ee_read_pos = 0;
    } else if (n == 9 + 64 || n == 17 + 64) {                /* write: "10" + address + 64 data bits + 0 */
        for (int b = 0; b < 8; b++) {
            uint8_t v = 0;
            for (int i = 0; i < 8; i++) v = (uint8_t)((v << 1) | GA.ee_bitbuf[2 + abits + b * 8 + i]);
            GA.save[(addr * 8 + (uint32_t)b) & 8191] = v;
        }
        GA.ee_state = 0;
    }
    GA.ee_nbits = 0;
}

/* ---- memory bus ----------------------------------------------------- */
static uint32_t ga_io_rd16(uint32_t off);
static void ga_io_wr16(uint32_t off, uint16_t v);
static void ga_io_wr8(uint32_t off, uint8_t v);

static inline uint32_t ga_vram_off(uint32_t a) { a &= 0x1FFFF; return a >= 0x18000 ? a - 0x8000 : a; }

static uint32_t ga_rom_rd16(uint32_t a)
{
    uint32_t o = a & 0x1FFFFFE;
    if (o < ga_rom_size) return (uint32_t)(ga_rom[o] | (ga_rom[o + 1] << 8));
    return (o >> 1) & 0xFFFF;
}

static uint32_t ga_rd8(uint32_t a)
{
    switch (a >> 24) {
    case 0: if (a < 0x4000) return GA.r[15] < 0x4010 ? ga_bios[a] : (GA.bios_last >> ((a & 3) * 8)) & 0xFF; break;
    case 2: return GA.ewram[a & 0x3FFFF];
    case 3: return GA.iwram[a & 0x7FFF];
    case 4: if ((a & 0xFFFFFF) < 0x400) return (ga_io_rd16(a & 0x3FE) >> ((a & 1) * 8)) & 0xFF; break;
    case 5: return GA.pal[a & 0x3FF];
    case 6: return GA.vram[ga_vram_off(a)];
    case 7: return GA.oam[a & 0x3FF];
    case 8: case 9: case 10: case 11: case 12: return (ga_rom_rd16(a) >> ((a & 1) * 8)) & 0xFF;
    case 13: return (ga_rom_rd16(a) >> ((a & 1) * 8)) & 0xFF;
    case 14: case 15:
        if (ga_save_type == 2 || ga_save_type == 3) return ga_flash_rd(a);
        if (ga_save_type == 4) return 0xFF;
        return GA.save[a & 0x7FFF];
    default: break;
    }
    return (GA.openbus >> ((a & 3) * 8)) & 0xFF;
}

static uint32_t ga_rd16(uint32_t a)
{
    a &= ~1u;
    switch (a >> 24) {
    case 0: if (a < 0x4000) return GA.r[15] < 0x4010 ? (uint32_t)(ga_bios[a] | (ga_bios[a + 1] << 8)) : (GA.bios_last >> ((a & 2) * 8)) & 0xFFFF; break;
    case 2: return (uint32_t)(GA.ewram[a & 0x3FFFF] | (GA.ewram[(a & 0x3FFFF) + 1] << 8));
    case 3: return (uint32_t)(GA.iwram[a & 0x7FFF] | (GA.iwram[(a & 0x7FFF) + 1] << 8));
    case 4: if ((a & 0xFFFFFF) < 0x400) return ga_io_rd16(a & 0x3FE); break;
    case 5: return (uint32_t)(GA.pal[a & 0x3FF] | (GA.pal[(a & 0x3FF) + 1] << 8));
    case 6: { uint32_t o = ga_vram_off(a); return (uint32_t)(GA.vram[o] | (GA.vram[o + 1] << 8)); }
    case 7: return (uint32_t)(GA.oam[a & 0x3FF] | (GA.oam[(a & 0x3FF) + 1] << 8));
    case 8: case 9: case 10: case 11: case 12: return ga_rom_rd16(a);
    case 13:
        if (ga_save_type == 4 && (ga_rom_size <= (16u << 20) || a >= 0x0DFFFF00)) return ga_ee_rd_bits();
        return ga_rom_rd16(a);
    case 14: case 15: { uint32_t b = ga_rd8(a); return b * 0x0101; }
    default: break;
    }
    return (GA.openbus >> ((a & 2) * 8)) & 0xFFFF;
}

static uint32_t ga_rd32(uint32_t a)
{
    a &= ~3u;
    switch (a >> 24) {
    case 0: if (a < 0x4000) return GA.r[15] < 0x4010 ? (uint32_t)(ga_bios[a] | (ga_bios[a + 1] << 8) | (ga_bios[a + 2] << 16) | ((uint32_t)ga_bios[a + 3] << 24)) : GA.bios_last; break;
    case 2: { const uint8_t *p = GA.ewram + (a & 0x3FFFF); return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }
    case 3: { const uint8_t *p = GA.iwram + (a & 0x7FFF); return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }
    case 4: if ((a & 0xFFFFFF) < 0x400) return ga_io_rd16(a & 0x3FC) | (ga_io_rd16((a & 0x3FC) + 2) << 16); break;
    case 5: { const uint8_t *p = GA.pal + (a & 0x3FF); return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }
    case 6: { const uint8_t *p = GA.vram + ga_vram_off(a); return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }
    case 7: { const uint8_t *p = GA.oam + (a & 0x3FF); return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }
    case 8: case 9: case 10: case 11: case 12: case 13: return ga_rd16(a) | (ga_rd16(a + 2) << 16);
    case 14: case 15: { uint32_t b = ga_rd8(a); return b * 0x01010101u; }
    default: break;
    }
    return GA.openbus;
}

static void ga_sram_wr(uint32_t a, uint8_t v)
{
    if (ga_save_type == 2 || ga_save_type == 3) ga_flash_wr(a, v);
    else if (ga_save_type != 4) GA.save[a & 0x7FFF] = v;
}

static void ga_wr8(uint32_t a, uint8_t v)
{
    switch (a >> 24) {
    case 2: GA.ewram[a & 0x3FFFF] = v; break;
    case 3: GA.iwram[a & 0x7FFF] = v; break;
    case 4: if ((a & 0xFFFFFF) < 0x400) ga_io_wr8(a & 0x3FF, v); break;
    case 5: GA.pal[a & 0x3FE] = v; GA.pal[(a & 0x3FE) + 1] = v; break;
    case 6: {
        uint32_t o = ga_vram_off(a);
        uint32_t lim = (GA.io[0] & 7) >= 3 ? 0x14000 : 0x10000;
        if (o < lim) { GA.vram[o & ~1u] = v; GA.vram[(o & ~1u) + 1] = v; }
        break;
    }
    case 14: case 15: ga_sram_wr(a, v); break;
    default: break;
    }
}

static void ga_wr16(uint32_t a, uint32_t v)
{
    a &= ~1u;
    switch (a >> 24) {
    case 2: { uint8_t *p = GA.ewram + (a & 0x3FFFF); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break; }
    case 3: { uint8_t *p = GA.iwram + (a & 0x7FFF); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break; }
    case 4: if ((a & 0xFFFFFF) < 0x400) ga_io_wr16(a & 0x3FE, (uint16_t)v); break;
    case 5: { uint8_t *p = GA.pal + (a & 0x3FF); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break; }
    case 6: { uint8_t *p = GA.vram + ga_vram_off(a); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break; }
    case 7: { uint8_t *p = GA.oam + (a & 0x3FF); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break; }
    case 13: if (ga_save_type == 4) ga_ee_wr_bit(v); break;
    case 14: case 15: ga_sram_wr(a, (uint8_t)(v >> ((a & 1) * 8))); break;
    default: break;
    }
}

static void ga_wr32(uint32_t a, uint32_t v)
{
    a &= ~3u;
    switch (a >> 24) {
    case 2: { uint8_t *p = GA.ewram + (a & 0x3FFFF); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); break; }
    case 3: { uint8_t *p = GA.iwram + (a & 0x7FFF); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); break; }
    case 4: if ((a & 0xFFFFFF) < 0x400) { ga_io_wr16(a & 0x3FC, (uint16_t)v); ga_io_wr16((a & 0x3FC) + 2, (uint16_t)(v >> 16)); } break;
    case 5: case 6: case 7: ga_wr16(a, v & 0xFFFF); ga_wr16(a + 2, v >> 16); break;
    case 14: case 15: ga_sram_wr(a, (uint8_t)(v >> ((a & 3) * 8))); break;
    default: break;
    }
}

/* ---- CPU ------------------------------------------------------------- */
#define GA_N 0x80000000u
#define GA_Z 0x40000000u
#define GA_C 0x20000000u
#define GA_V 0x10000000u
#define GA_T 0x20u
#define GA_I 0x80u
#define GA_F 0x40u

static inline int ga_bank(uint32_t mode)
{
    switch (mode & 0x1F) {
    case 0x11: return 1;
    case 0x12: return 2;
    case 0x13: return 3;
    case 0x17: return 4;
    case 0x1B: return 5;
    default: return 0;
    }
}

static void ga_set_cpsr_mode(uint32_t nm)
{
    int ob = ga_bank(GA.cpsr), nb = ga_bank(nm);
    if (ob != nb) {
        GA.r13b[ob] = GA.r[13]; GA.r14b[ob] = GA.r[14];
        if (ob == 1) for (int i = 0; i < 5; i++) { GA.fiq_b[i] = GA.r[8 + i]; GA.r[8 + i] = GA.usr_b[i]; }
        if (nb == 1) for (int i = 0; i < 5; i++) { GA.usr_b[i] = GA.r[8 + i]; GA.r[8 + i] = GA.fiq_b[i]; }
        GA.r[13] = GA.r13b[nb]; GA.r[14] = GA.r14b[nb];
    }
    GA.cpsr = (GA.cpsr & ~0x1Fu) | (nm & 0x1F);
}

static void ga_write_cpsr(uint32_t v, uint32_t mask)     /* mask: bit0 = control byte, bit3 = flags byte */
{
    uint32_t nv = GA.cpsr;
    if (mask & 8) nv = (nv & 0x00FFFFFFu) | (v & 0xFF000000u);
    if ((mask & 1) && (GA.cpsr & 0x1F) != 0x10) {
        nv = (nv & ~0xFFu) | (v & 0xFF);
        ga_set_cpsr_mode(nv & 0x1F);
    }
    GA.cpsr = nv;
}

static inline void ga_restore_spsr(void)
{
    int b = ga_bank(GA.cpsr);
    if (!b) return;
    uint32_t sp = GA.spsr[b];
    ga_set_cpsr_mode(sp & 0x1F);
    GA.cpsr = sp;
}

static inline int ga_cond(uint32_t c)
{
    uint32_t f = GA.cpsr;
    int n = !!(f & GA_N), z = !!(f & GA_Z), cc = !!(f & GA_C), v = !!(f & GA_V);
    switch (c) {
    case 0: return z;
    case 1: return !z;
    case 2: return cc;
    case 3: return !cc;
    case 4: return n;
    case 5: return !n;
    case 6: return v;
    case 7: return !v;
    case 8: return cc && !z;
    case 9: return !cc || z;
    case 10: return n == v;
    case 11: return n != v;
    case 12: return !z && n == v;
    case 13: return z || n != v;
    case 14: return 1;
    default: return 0;
    }
}

static void ga_exception(uint32_t mode, uint32_t vec, uint32_t lr)
{
    uint32_t old = GA.cpsr;
    ga_set_cpsr_mode(mode);
    GA.spsr[ga_bank(mode)] = old;
    GA.r[14] = lr;
    GA.cpsr = (GA.cpsr & ~GA_T) | GA_I;
    GA.r[15] = vec;
    GA.icyc += 3;
    GA.seq = 0;
}

static inline void ga_branch_to(uint32_t addr)           /* ARM-state target */
{
    GA.r[15] = addr & ~3u;
    GA.icyc += 2;
    GA.seq = 0;
}

static inline uint32_t ga_ror(uint32_t v, unsigned n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }

static inline uint32_t ga_rd_aligned(uint32_t a, int sz)   /* LDR semantics: rotated unaligned reads */
{
    if (sz == 2) return ga_ror(ga_rd32(a), (a & 3) * 8);
    if (sz == 1) return ga_ror(ga_rd16(a), (a & 1) * 8);
    return ga_rd8(a);
}

#define RN(n) ((n) == 15 ? GA.r[15] + 4 : GA.r[n])

static inline uint32_t ga_user_reg(int i)
{
    int b = ga_bank(GA.cpsr);
    if (i >= 8 && i <= 12) return b == 1 ? GA.usr_b[i - 8] : GA.r[i];
    if (i == 13 || i == 14) return b ? (i == 13 ? GA.r13b[0] : GA.r14b[0]) : GA.r[i];
    return GA.r[i];
}
static inline void ga_set_user_reg(int i, uint32_t v)
{
    int b = ga_bank(GA.cpsr);
    if (i >= 8 && i <= 12) { if (b == 1) GA.usr_b[i - 8] = v; else GA.r[i] = v; }
    else if (i == 13 || i == 14) { if (b) { if (i == 13) GA.r13b[0] = v; else GA.r14b[0] = v; } else GA.r[i] = v; }
    else GA.r[i] = v;
}

/* barrel shifter: returns the value, *c is the carry out (initialised to the carry in) */
static uint32_t ga_shift(uint32_t v, int type, uint32_t amt, int imm, int *c)
{
    if (imm) {
        switch (type) {
        case 0: if (amt) { *c = (v >> (32 - amt)) & 1; v <<= amt; } return v;
        case 1: if (!amt) { *c = v >> 31; return 0; } *c = (v >> (amt - 1)) & 1; return v >> amt;
        case 2: if (!amt) { *c = v >> 31; return (uint32_t)((int32_t)v >> 31); } *c = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt);
        default:
            if (!amt) { uint32_t nc = v & 1; v = ((uint32_t)*c << 31) | (v >> 1); *c = (int)nc; return v; }
            *c = (v >> (amt - 1)) & 1; return ga_ror(v, amt);
        }
    }
    amt &= 0xFF;
    if (!amt) return v;
    switch (type) {
    case 0: if (amt < 32) { *c = (v >> (32 - amt)) & 1; return v << amt; } *c = amt == 32 ? (int)(v & 1) : 0; return 0;
    case 1: if (amt < 32) { *c = (v >> (amt - 1)) & 1; return v >> amt; } *c = amt == 32 ? (int)(v >> 31) : 0; return 0;
    case 2: if (amt < 32) { *c = (v >> (amt - 1)) & 1; return (uint32_t)((int32_t)v >> amt); } *c = (int)(v >> 31); return (uint32_t)((int32_t)v >> 31);
    default: amt &= 31; if (!amt) { *c = (int)(v >> 31); return v; } *c = (v >> (amt - 1)) & 1; return ga_ror(v, amt);
    }
}

static inline void ga_setnz(uint32_t r) { GA.cpsr = (GA.cpsr & ~(GA_N | GA_Z)) | (r & GA_N) | (r ? 0 : GA_Z); }
static inline void ga_setc(int c) { GA.cpsr = (GA.cpsr & ~GA_C) | (c ? GA_C : 0); }
static inline void ga_setv(int v) { GA.cpsr = (GA.cpsr & ~GA_V) | (v ? GA_V : 0); }

static uint32_t ga_add(uint32_t a, uint32_t b, uint32_t cin, int s)
{
    uint64_t r = (uint64_t)a + b + cin;
    uint32_t res = (uint32_t)r;
    if (s) { ga_setnz(res); ga_setc(r >> 32); ga_setv((~(a ^ b) & (a ^ res)) >> 31); }
    return res;
}
static uint32_t ga_sub(uint32_t a, uint32_t b, uint32_t borrow, int s)   /* a - b - borrow */
{
    uint32_t res = a - b - borrow;
    if (s) { ga_setnz(res); ga_setc((uint64_t)a >= (uint64_t)b + borrow); ga_setv(((a ^ b) & (a ^ res)) >> 31); }
    return res;
}

/* executes the ALU operation of a data-processing instruction; returns the result, *wr = write back? */
static uint32_t ga_dp(int opc, uint32_t a, uint32_t b, int s, int sc, int *wr)
{
    uint32_t r;
    *wr = 1;
    int cin = !!(GA.cpsr & GA_C);
    switch (opc) {
    case 0: r = a & b; goto logic;
    case 1: r = a ^ b; goto logic;
    case 2: return ga_sub(a, b, 0, s);
    case 3: return ga_sub(b, a, 0, s);
    case 4: return ga_add(a, b, 0, s);
    case 5: return ga_add(a, b, (uint32_t)cin, s);
    case 6: return ga_sub(a, b, (uint32_t)!cin, s);
    case 7: return ga_sub(b, a, (uint32_t)!cin, s);
    case 8: *wr = 0; r = a & b; goto logic;
    case 9: *wr = 0; r = a ^ b; goto logic;
    case 10: *wr = 0; return ga_sub(a, b, 0, s);
    case 11: *wr = 0; return ga_add(a, b, 0, s);
    case 12: r = a | b; goto logic;
    case 13: r = b; goto logic;
    case 14: r = a & ~b; goto logic;
    default: r = ~b; goto logic;
    }
logic:
    if (s) { ga_setnz(r); ga_setc(sc); }
    return r;
}

static int ga_mul_cycles(uint32_t m)
{
    if ((m & 0xFFFFFF00u) == 0 || (m & 0xFFFFFF00u) == 0xFFFFFF00u) return 1;
    if ((m & 0xFFFF0000u) == 0 || (m & 0xFFFF0000u) == 0xFFFF0000u) return 2;
    if ((m & 0xFF000000u) == 0 || (m & 0xFF000000u) == 0xFF000000u) return 3;
    return 4;
}

static void ga_arm_block(uint32_t op)
{
    int rn = (op >> 16) & 15, p = (op >> 24) & 1, u = (op >> 23) & 1, sbit = (op >> 22) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
    uint32_t list = op & 0xFFFF, base = GA.r[rn];
    int count = __builtin_popcount(list);
    uint32_t wb, addr;
    int empty = 0;
    if (!list) { empty = 1; count = 16; list = 0x8000; }
    if (u) { addr = p ? base + 4 : base; wb = base + (uint32_t)count * 4; }
    else { addr = p ? base - (uint32_t)count * 4 : base - (uint32_t)count * 4 + 4; wb = base - (uint32_t)count * 4; }
    addr &= ~3u;
    int user = sbit && (!l || !(list & 0x8000));
    int first = 1, seq = GA.seq;
    GA.icyc += 1;
    if (!l) {                                                   /* STM */
        int lowest = __builtin_ctz(list);
        for (int i = 0; i < 16; i++) {
            if (!(list & (1u << i))) continue;
            uint32_t v;
            if (i == 15) v = GA.r[15] + 8;
            else if (i == rn && w) v = (i == lowest) ? base : wb;
            else v = user ? ga_user_reg(i) : GA.r[i];
            ga_cost(addr, 2, first ? 0 : 1); first = 0;
            ga_wr32(addr, v);
            addr += 4;
        }
        if (w) GA.r[rn] = empty ? (u ? base + 0x40 : base - 0x40) : wb;
        GA.seq = 0;
    } else {                                                    /* LDM */
        if (w && !(list & (1u << rn))) GA.r[rn] = empty ? (u ? base + 0x40 : base - 0x40) : wb;
        else if (w && (list & (1u << rn))) { /* loaded value wins */ }
        for (int i = 0; i < 16; i++) {
            if (!(list & (1u << i))) continue;
            ga_cost(addr, 2, first ? 0 : 1); first = 0;
            uint32_t v = ga_rd32(addr);
            addr += 4;
            if (i == 15) {
                if (sbit) ga_restore_spsr();
                if (GA.cpsr & GA_T) { GA.r[15] = v & ~1u; } else GA.r[15] = v & ~3u;
                GA.icyc += 2; GA.seq = 0;
            } else if (user) ga_set_user_reg(i, v);
            else GA.r[i] = v;
        }
        GA.icyc += 1;
        (void)seq;
        GA.seq = 0;
    }
}

static void ga_arm_step(uint32_t op)
{
    uint32_t cond = op >> 28;
    if (cond != 14 && !ga_cond(cond)) return;
    switch ((op >> 25) & 7) {
    case 0: case 1: {
        int imm = (op >> 25) & 1;
        if (!imm) {
            if ((op & 0x0FFFFFF0u) == 0x012FFF10u) {                     /* BX */
                uint32_t t = GA.r[op & 15];
                if (t & 1) { GA.cpsr |= GA_T; GA.r[15] = t & ~1u; } else GA.r[15] = t & ~3u;
                GA.icyc += 2; GA.seq = 0;
                return;
            }
            if ((op & 0x0FC000F0u) == 0x00000090u) {                     /* MUL / MLA */
                int rd = (op >> 16) & 15, rn = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
                uint32_t res = GA.r[rm] * GA.r[rs];
                if (op & (1u << 21)) { res += GA.r[rn]; GA.icyc++; }
                GA.r[rd] = res;
                if (op & (1u << 20)) ga_setnz(res);
                GA.icyc += ga_mul_cycles(GA.r[rs]);
                return;
            }
            if ((op & 0x0F8000F0u) == 0x00800090u) {                     /* UMULL UMLAL SMULL SMLAL */
                int rdh = (op >> 16) & 15, rdl = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
                uint64_t res;
                if (op & (1u << 22)) res = (uint64_t)((int64_t)(int32_t)GA.r[rm] * (int64_t)(int32_t)GA.r[rs]);
                else res = (uint64_t)GA.r[rm] * GA.r[rs];
                if (op & (1u << 21)) { res += ((uint64_t)GA.r[rdh] << 32) | GA.r[rdl]; GA.icyc++; }
                GA.r[rdl] = (uint32_t)res; GA.r[rdh] = (uint32_t)(res >> 32);
                if (op & (1u << 20)) { GA.cpsr = (GA.cpsr & ~(GA_N | GA_Z)) | ((res >> 63) ? GA_N : 0) | (res ? 0 : GA_Z); }
                GA.icyc += ga_mul_cycles(GA.r[rs]) + 1;
                return;
            }
            if ((op & 0x0FB00FF0u) == 0x01000090u) {                     /* SWP / SWPB */
                int rn = (op >> 16) & 15, rd = (op >> 12) & 15, rm = op & 15;
                uint32_t a = GA.r[rn], t;
                if (op & (1u << 22)) { t = ga_rd8(a); ga_wr8(a, (uint8_t)GA.r[rm]); }
                else { t = ga_rd_aligned(a, 2); ga_wr32(a, GA.r[rm]); }
                GA.r[rd] = t;
                ga_cost(a, op & (1u << 22) ? 0 : 2, 0); ga_cost(a, op & (1u << 22) ? 0 : 2, 0); GA.icyc += 1; GA.seq = 0;
                return;
            }
            if ((op & 0x0E000090u) == 0x00000090u) {                     /* halfword / signed transfers */
                int p = (op >> 24) & 1, u = (op >> 23) & 1, i22 = (op >> 22) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
                int rn = (op >> 16) & 15, rd = (op >> 12) & 15, sh = (op >> 5) & 3;
                uint32_t off = i22 ? (((op >> 4) & 0xF0) | (op & 15)) : GA.r[op & 15];
                uint32_t base = RN(rn), addr = base;
                uint32_t nb = u ? base + off : base - off;
                if (p) addr = nb;
                if (!l) {
                    uint32_t v = rd == 15 ? GA.r[15] + 8 : GA.r[rd];
                    if (sh == 1) { ga_cost(addr, 1, 0); ga_wr16(addr, v); }
                    GA.seq = 0;
                } else {
                    uint32_t v;
                    ga_cost(addr, sh == 2 ? 0 : 1, 0);
                    if (sh == 1) v = ga_ror(ga_rd16(addr), (addr & 1) * 8);
                    else if (sh == 2) v = (uint32_t)(int32_t)(int8_t)ga_rd8(addr);
                    else v = (addr & 1) ? (uint32_t)(int32_t)(int8_t)ga_rd8(addr) : (uint32_t)(int32_t)(int16_t)ga_rd16(addr);
                    if (!p || w) GA.r[rn] = nb;
                    GA.r[rd] = v;
                    GA.icyc += 1;
                    if (rd == 15) { GA.r[15] &= ~3u; GA.icyc += 2; }
                    GA.seq = 0;
                    return;
                }
                if (!p || w) GA.r[rn] = nb;
                return;
            }
            if ((op & 0x0F900000u) == 0x01000000u) {                     /* MRS / MSR / misc (S bit clear on test opcodes) */
                if ((op & 0x0FBF0FFFu) == 0x010F0000u) {                 /* MRS */
                    int rd = (op >> 12) & 15;
                    GA.r[rd] = (op & (1u << 22)) ? GA.spsr[ga_bank(GA.cpsr)] : GA.cpsr;
                    return;
                }
                if ((op & 0x0FB0FFF0u) == 0x0120F000u) {                 /* MSR reg */
                    uint32_t v = GA.r[op & 15], m = ((op >> 16) & 1) | (((op >> 19) & 1) << 3);
                    if (op & (1u << 22)) { int b = ga_bank(GA.cpsr); if (b) GA.spsr[b] = (GA.spsr[b] & ~((m & 8 ? 0xFF000000u : 0) | (m & 1 ? 0xFFu : 0))) | (v & ((m & 8 ? 0xFF000000u : 0) | (m & 1 ? 0xFFu : 0))); }
                    else ga_write_cpsr(v, m);
                    return;
                }
            }
        }
        /* data processing */
        int opc = (op >> 21) & 15, s = (op >> 20) & 1, rn = (op >> 16) & 15, rd = (op >> 12) & 15;
        if (imm && (opc >= 8 && opc <= 11) && !s) {                     /* MSR immediate */
            if ((op & 0x0FB0F000u) == 0x0320F000u) {
                uint32_t v = ga_ror(op & 0xFF, ((op >> 8) & 15) * 2), m = ((op >> 16) & 1) | (((op >> 19) & 1) << 3);
                if (op & (1u << 22)) { int b = ga_bank(GA.cpsr); if (b) GA.spsr[b] = (GA.spsr[b] & ~((m & 8 ? 0xFF000000u : 0) | (m & 1 ? 0xFFu : 0))) | (v & ((m & 8 ? 0xFF000000u : 0) | (m & 1 ? 0xFFu : 0))); }
                else ga_write_cpsr(v, m);
            }
            return;
        }
        uint32_t a, b;
        int sc = !!(GA.cpsr & GA_C);
        if (imm) {
            b = ga_ror(op & 0xFF, ((op >> 8) & 15) * 2);
            if (((op >> 8) & 15)) sc = (int)(b >> 31);
            a = RN(rn);
        } else {
            uint32_t rm = op & 15, v = RN(rm);
            int type = (op >> 5) & 3;
            if (op & 0x10) {                                            /* shift by register: PC reads +12 */
                if (rm == 15) v = GA.r[15] + 8;
                a = rn == 15 ? GA.r[15] + 8 : GA.r[rn];
                b = ga_shift(v, type, GA.r[(op >> 8) & 15], 0, &sc);
                GA.icyc += 1;
            } else {
                b = ga_shift(v, type, (op >> 7) & 31, 1, &sc);
                a = RN(rn);
            }
        }
        int wr;
        uint32_t res = ga_dp(opc, a, b, s && rd != 15, sc, &wr);
        if (wr) {
            if (rd == 15) {
                if (s) ga_restore_spsr();
                GA.r[15] = res & ((GA.cpsr & GA_T) ? ~1u : ~3u);
                GA.icyc += 2; GA.seq = 0;
            } else GA.r[rd] = res;
        } else if (s && rd == 15) ga_restore_spsr();
        return;
    }
    case 2: case 3: {
        if ((op >> 25) & 1 && (op & 0x10)) {                            /* undefined */
            ga_exception(0x1B, 0x04, GA.r[15]);
            return;
        }
        int reg = (op >> 25) & 1, p = (op >> 24) & 1, u = (op >> 23) & 1, bt = (op >> 22) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
        int rn = (op >> 16) & 15, rd = (op >> 12) & 15;
        uint32_t off;
        if (!reg) off = op & 0xFFF;
        else { int c = !!(GA.cpsr & GA_C); off = ga_shift(RN(op & 15), (op >> 5) & 3, (op >> 7) & 31, 1, &c); }
        uint32_t base = RN(rn), nb = u ? base + off : base - off, addr = p ? nb : base;
        if (l) {
            uint32_t v;
            ga_cost(addr, bt ? 0 : 2, 0);
            v = ga_rd_aligned(addr, bt ? 0 : 2);
            if (!p || w) GA.r[rn] = nb;
            GA.icyc += 1;
            if (rd == 15) { GA.r[15] = v & ~3u; GA.icyc += 2; }
            else GA.r[rd] = v;
            GA.seq = 0;
        } else {
            uint32_t v = rd == 15 ? GA.r[15] + 8 : GA.r[rd];
            ga_cost(addr, bt ? 0 : 2, 0);
            if (bt) ga_wr8(addr, (uint8_t)v); else ga_wr32(addr, v);
            if (!p || w) GA.r[rn] = nb;
            GA.seq = 0;
        }
        return;
    }
    case 4: ga_arm_block(op); return;
    case 5: {
        int32_t off = (int32_t)(op << 8) >> 6;
        if (op & (1u << 24)) GA.r[14] = GA.r[15];
        ga_branch_to(GA.r[15] + 4 + (uint32_t)off);
        return;
    }
    case 6: ga_exception(0x1B, 0x04, GA.r[15]); return;                  /* coprocessor: undefined on the GBA */
    default:
        if (op & (1u << 24)) ga_exception(0x13, 0x08, GA.r[15]);        /* SWI */
        else ga_exception(0x1B, 0x04, GA.r[15]);
        return;
    }
}

/* ---- Thumb ----------------------------------------------------------- */
#define TR(n) ((n) == 15 ? GA.r[15] + 2 : GA.r[n])

static void ga_thumb_step(uint32_t op)
{
    int rd, rs, rn;
    switch (op >> 11) {
    case 0: case 1: case 2: {                                       /* shift by immediate */
        rd = op & 7; rs = (op >> 3) & 7;
        int c = !!(GA.cpsr & GA_C);
        uint32_t v = ga_shift(GA.r[rs], (int)(op >> 11), (op >> 6) & 31, 1, &c);
        GA.r[rd] = v; ga_setnz(v); ga_setc(c);
        return;
    }
    case 3: {                                                       /* add / subtract */
        rd = op & 7; rs = (op >> 3) & 7;
        uint32_t b = (op & (1u << 10)) ? (op >> 6) & 7 : GA.r[(op >> 6) & 7];
        GA.r[rd] = (op & (1u << 9)) ? ga_sub(GA.r[rs], b, 0, 1) : ga_add(GA.r[rs], b, 0, 1);
        return;
    }
    case 4: case 5: case 6: case 7: {                               /* mov / cmp / add / sub immediate */
        rd = (op >> 8) & 7;
        uint32_t imm = op & 0xFF;
        switch ((op >> 11) & 3) {
        case 0: GA.r[rd] = imm; ga_setnz(imm); break;
        case 1: ga_sub(GA.r[rd], imm, 0, 1); break;
        case 2: GA.r[rd] = ga_add(GA.r[rd], imm, 0, 1); break;
        default: GA.r[rd] = ga_sub(GA.r[rd], imm, 0, 1); break;
        }
        return;
    }
    case 8: {
        if (!(op & (1u << 10))) {                                   /* ALU */
            rd = op & 7; rs = (op >> 3) & 7;
            uint32_t a = GA.r[rd], b = GA.r[rs], r;
            int c = !!(GA.cpsr & GA_C), wr;
            switch ((op >> 6) & 15) {
            case 0: r = ga_dp(0, a, b, 1, c, &wr); GA.r[rd] = r; break;
            case 1: r = ga_dp(1, a, b, 1, c, &wr); GA.r[rd] = r; break;
            case 2: r = ga_shift(a, 0, b, 0, &c); ga_setnz(r); ga_setc(c); GA.r[rd] = r; GA.icyc++; break;
            case 3: r = ga_shift(a, 1, b, 0, &c); ga_setnz(r); ga_setc(c); GA.r[rd] = r; GA.icyc++; break;
            case 4: r = ga_shift(a, 2, b, 0, &c); ga_setnz(r); ga_setc(c); GA.r[rd] = r; GA.icyc++; break;
            case 5: GA.r[rd] = ga_dp(5, a, b, 1, c, &wr); break;
            case 6: GA.r[rd] = ga_dp(6, a, b, 1, c, &wr); break;
            case 7: r = ga_shift(a, 3, b, 0, &c); ga_setnz(r); ga_setc(c); GA.r[rd] = r; GA.icyc++; break;
            case 8: ga_dp(8, a, b, 1, c, &wr); break;
            case 9: GA.r[rd] = ga_sub(0, b, 0, 1); break;
            case 10: ga_sub(a, b, 0, 1); break;
            case 11: ga_add(a, b, 0, 1); break;
            case 12: GA.r[rd] = ga_dp(12, a, b, 1, c, &wr); break;
            case 13: r = a * b; GA.r[rd] = r; ga_setnz(r); GA.icyc += ga_mul_cycles(a); break;
            case 14: GA.r[rd] = ga_dp(14, a, b, 1, c, &wr); break;
            default: GA.r[rd] = ga_dp(15, a, b, 1, c, &wr); break;
            }
            return;
        }
        rd = (op & 7) | ((op >> 4) & 8); rs = (op >> 3) & 15;       /* hi register operations / BX */
        uint32_t b = TR(rs);
        switch ((op >> 8) & 3) {
        case 0: { uint32_t r = TR(rd) + b; if (rd == 15) { GA.r[15] = r & ~1u; GA.icyc += 2; GA.seq = 0; } else GA.r[rd] = r; break; }
        case 1: ga_sub(TR(rd), b, 0, 1); break;
        case 2: if (rd == 15) { GA.r[15] = b & ~1u; GA.icyc += 2; GA.seq = 0; } else GA.r[rd] = b; break;
        default:
            if (b & 1) GA.r[15] = b & ~1u;
            else { GA.cpsr &= ~GA_T; GA.r[15] = b & ~3u; }
            GA.icyc += 2; GA.seq = 0;
            break;
        }
        return;
    }
    case 9: {                                                       /* PC-relative load */
        rd = (op >> 8) & 7;
        uint32_t a = ((GA.r[15] + 2) & ~3u) + (op & 0xFF) * 4;
        ga_cost(a, 2, 0);
        GA.r[rd] = ga_rd32(a);
        GA.icyc += 1; GA.seq = 0;
        return;
    }
    case 10: case 11: {
        rd = op & 7; rn = (op >> 3) & 7;
        uint32_t a = GA.r[rn] + GA.r[(op >> 6) & 7];
        if (!(op & (1u << 9))) {                                    /* load/store register offset */
            int l = (op >> 11) & 1, bt = (op >> 10) & 1;
            ga_cost(a, bt ? 0 : 2, 0);
            if (l) { GA.r[rd] = ga_rd_aligned(a, bt ? 0 : 2); GA.icyc += 1; }
            else if (bt) ga_wr8(a, (uint8_t)GA.r[rd]); else ga_wr32(a, GA.r[rd]);
        } else {                                                    /* halfword / sign-extended */
            switch ((op >> 10) & 3) {
            case 0: ga_cost(a, 1, 0); ga_wr16(a, GA.r[rd]); break;
            case 1: ga_cost(a, 0, 0); GA.r[rd] = (uint32_t)(int32_t)(int8_t)ga_rd8(a); GA.icyc += 1; break;
            case 2: ga_cost(a, 1, 0); GA.r[rd] = ga_ror(ga_rd16(a), (a & 1) * 8); GA.icyc += 1; break;
            default: ga_cost(a, 1, 0);
                GA.r[rd] = (a & 1) ? (uint32_t)(int32_t)(int8_t)ga_rd8(a) : (uint32_t)(int32_t)(int16_t)ga_rd16(a);
                GA.icyc += 1; break;
            }
        }
        GA.seq = 0;
        return;
    }
    case 12: case 13: case 14: case 15: {                           /* load/store immediate offset */
        rd = op & 7; rn = (op >> 3) & 7;
        uint32_t imm = (op >> 6) & 31;
        int bt = (op >> 12) & 1, l = (op >> 11) & 1;
        uint32_t a = GA.r[rn] + (bt ? imm : imm * 4);
        ga_cost(a, bt ? 0 : 2, 0);
        if (l) { GA.r[rd] = ga_rd_aligned(a, bt ? 0 : 2); GA.icyc += 1; }
        else if (bt) ga_wr8(a, (uint8_t)GA.r[rd]); else ga_wr32(a, GA.r[rd]);
        GA.seq = 0;
        return;
    }
    case 16: case 17: {                                             /* halfword immediate */
        rd = op & 7; rn = (op >> 3) & 7;
        uint32_t a = GA.r[rn] + ((op >> 6) & 31) * 2;
        ga_cost(a, 1, 0);
        if (op & (1u << 11)) { GA.r[rd] = ga_ror(ga_rd16(a), (a & 1) * 8); GA.icyc += 1; }
        else ga_wr16(a, GA.r[rd]);
        GA.seq = 0;
        return;
    }
    case 18: case 19: {                                             /* SP-relative load/store */
        rd = (op >> 8) & 7;
        uint32_t a = GA.r[13] + (op & 0xFF) * 4;
        ga_cost(a, 2, 0);
        if (op & (1u << 11)) { GA.r[rd] = ga_rd_aligned(a, 2); GA.icyc += 1; }
        else ga_wr32(a, GA.r[rd]);
        GA.seq = 0;
        return;
    }
    case 20: case 21:                                               /* load address */
        rd = (op >> 8) & 7;
        GA.r[rd] = ((op >> 11) & 1 ? GA.r[13] : ((GA.r[15] + 2) & ~3u)) + (op & 0xFF) * 4;
        return;
    case 22: case 23: {
        if ((op & 0xFF00) == 0xB000) {                              /* add offset to SP */
            uint32_t off = (op & 0x7F) * 4;
            GA.r[13] = (op & 0x80) ? GA.r[13] - off : GA.r[13] + off;
            return;
        }
        if ((op & 0x0600) != 0x0400) { ga_exception(0x1B, 0x04, GA.r[15]); return; }
        int l = (op >> 11) & 1, rbit = (op >> 8) & 1;
        uint32_t list = op & 0xFF;
        int n = __builtin_popcount(list) + rbit;
        int first = 1;
        GA.icyc += 1;
        if (!l) {                                                   /* PUSH */
            uint32_t a = GA.r[13] - (uint32_t)n * 4;
            GA.r[13] = a;
            for (int i = 0; i < 8; i++) if (list & (1u << i)) { ga_cost(a, 2, first ? 0 : 1); first = 0; ga_wr32(a, GA.r[i]); a += 4; }
            if (rbit) { ga_cost(a, 2, first ? 0 : 1); ga_wr32(a, GA.r[14]); }
        } else {                                                    /* POP */
            uint32_t a = GA.r[13];
            for (int i = 0; i < 8; i++) if (list & (1u << i)) { ga_cost(a, 2, first ? 0 : 1); first = 0; GA.r[i] = ga_rd32(a); a += 4; }
            if (rbit) { ga_cost(a, 2, first ? 0 : 1); GA.r[15] = ga_rd32(a) & ~1u; a += 4; GA.icyc += 2; }
            GA.r[13] = a;
            GA.icyc += 1;
        }
        GA.seq = 0;
        return;
    }
    case 24: case 25: {                                             /* STMIA / LDMIA */
        rn = (op >> 8) & 7;
        uint32_t list = op & 0xFF, a = GA.r[rn];
        int n = __builtin_popcount(list), first = 1;
        GA.icyc += 1;
        if (!n) {                                                   /* empty list: transfers r15, base += 0x40 */
            if (op & (1u << 11)) { GA.r[15] = ga_rd32(a) & ~1u; GA.icyc += 2; }
            else ga_wr32(a, GA.r[15] + 4);
            GA.r[rn] = a + 0x40; GA.seq = 0;
            return;
        }
        uint32_t wb = a + (uint32_t)n * 4;
        if (op & (1u << 11)) {
            for (int i = 0; i < 8; i++) if (list & (1u << i)) { ga_cost(a, 2, first ? 0 : 1); first = 0; GA.r[i] = ga_rd32(a); a += 4; }
            if (!(list & (1u << rn))) GA.r[rn] = wb;
            GA.icyc += 1;
        } else {
            int lowest = __builtin_ctz(list);
            for (int i = 0; i < 8; i++) if (list & (1u << i)) {
                ga_cost(a, 2, first ? 0 : 1); first = 0;
                ga_wr32(a, (i == rn && i != lowest) ? wb : GA.r[i]);
                a += 4;
            }
            GA.r[rn] = wb;
        }
        GA.seq = 0;
        return;
    }
    case 26: case 27: {                                             /* conditional branch / SWI */
        uint32_t cond = (op >> 8) & 15;
        if (cond == 15) { ga_exception(0x13, 0x08, GA.r[15]); return; }
        if (cond == 14) { ga_exception(0x1B, 0x04, GA.r[15]); return; }
        if (ga_cond(cond)) {
            GA.r[15] = GA.r[15] + 2 + (uint32_t)((int32_t)(int8_t)(op & 0xFF) * 2);
            GA.icyc += 2; GA.seq = 0;
        }
        return;
    }
    case 28: {                                                      /* unconditional branch */
        int32_t off = (int32_t)(op << 21) >> 20;
        GA.r[15] = GA.r[15] + 2 + (uint32_t)off;
        GA.icyc += 2; GA.seq = 0;
        return;
    }
    case 30: {                                                      /* BL prefix */
        int32_t off = (int32_t)(op << 21) >> 9;
        GA.r[14] = GA.r[15] + 2 + (uint32_t)off;
        return;
    }
    case 31: {                                                      /* BL suffix */
        uint32_t t = GA.r[14] + ((op & 0x7FF) << 1);
        GA.r[14] = GA.r[15] | 1;
        GA.r[15] = t & ~1u;
        GA.icyc += 2; GA.seq = 0;
        return;
    }
    default:
        ga_exception(0x1B, 0x04, GA.r[15]);
        return;
    }
}

static void ga_cpu_step(void)
{
    GA.icyc = 0;
    uint32_t pc = GA.r[15];
    if (GA.cpsr & GA_T) {
        uint32_t op = ga_rd16(pc);
        ga_cost(pc, 1, GA.seq);
        GA.seq = 1;
        GA.openbus = op | (op << 16);
        if (pc < 0x4000) GA.bios_last = GA.openbus;
        GA.r[15] = pc + 2;
        ga_thumb_step(op);
    } else {
        uint32_t op = ga_rd32(pc);
        ga_cost(pc, 2, GA.seq);
        GA.seq = 1;
        GA.openbus = op;
        if (pc < 0x4000) GA.bios_last = op;
        GA.r[15] = pc + 4;
        ga_arm_step(op);
    }
}

/* ---- video ------------------------------------------------------------ */
#define IO16(o) ((uint16_t)(GA.io[(o)] | (GA.io[(o) + 1] << 8)))

static uint16_t ga_bgl[4][240];                 /* BG line buffers, 0x8000 = transparent */
static uint16_t ga_objc[240];
static uint8_t ga_objp[240], ga_objm[240], ga_objw[240];

static inline uint16_t ga_pal(unsigned idx) { return (uint16_t)((GA.pal[idx * 2] | (GA.pal[idx * 2 + 1] << 8)) & 0x7FFF); }

static void ga_render_text_bg(int bg, int y, uint16_t *out)
{
    uint16_t cnt = IO16(0x08 + 2 * bg);
    unsigned cbase = ((cnt >> 2) & 3) * 0x4000, sbase = ((cnt >> 8) & 31) * 0x800, size = cnt >> 14;
    int bpp8 = (cnt >> 7) & 1, mos = (cnt >> 6) & 1;
    unsigned hofs = IO16(0x10 + 4 * bg) & 0x1FF, vofs = IO16(0x12 + 4 * bg) & 0x1FF;
    unsigned w = (size & 1) ? 512 : 256, h = (size & 2) ? 512 : 256;
    unsigned mw = (IO16(0x4C) & 15) + 1, mh = ((IO16(0x4C) >> 4) & 15) + 1;
    int yy = mos ? y - (int)(y % mh) : y;
    unsigned py = ((unsigned)yy + vofs) & (h - 1);
    for (int x = 0; x < 240; x++) {
        unsigned xx = mos ? (unsigned)(x - (int)(x % mw)) : (unsigned)x;
        unsigned px = (xx + hofs) & (w - 1);
        unsigned sx = px >> 3, sy = py >> 3;
        unsigned blk = size == 0 ? 0 : size == 1 ? (sx >> 5) : size == 2 ? (sy >> 5) : ((sx >> 5) + ((sy >> 5) << 1));
        unsigned ma = sbase + blk * 0x800 + (((sy & 31) << 5) + (sx & 31)) * 2;
        if (ma + 1 >= 0x18000) { out[x] = 0x8000; continue; }
        unsigned e = (unsigned)(GA.vram[ma] | (GA.vram[ma + 1] << 8));
        unsigned tile = e & 0x3FF, tx = px & 7, ty = py & 7;
        if (e & 0x400) tx = 7 - tx;
        if (e & 0x800) ty = 7 - ty;
        unsigned col;
        if (!bpp8) {
            unsigned a = cbase + tile * 32 + ty * 4 + (tx >> 1);
            if (a >= 0x18000) { out[x] = 0x8000; continue; }
            unsigned b = GA.vram[a];
            col = (tx & 1) ? b >> 4 : b & 15;
            out[x] = col ? ga_pal((e >> 12) * 16 + col) : 0x8000;
        } else {
            unsigned a = cbase + tile * 64 + ty * 8 + tx;
            if (a >= 0x18000) { out[x] = 0x8000; continue; }
            col = GA.vram[a];
            out[x] = col ? ga_pal(col) : 0x8000;
        }
    }
}

static void ga_render_affine_bg(int bg, uint16_t *out, int32_t x0, int32_t y0)
{
    uint16_t cnt = IO16(0x08 + 2 * bg);
    unsigned cbase = ((cnt >> 2) & 3) * 0x4000, sbase = ((cnt >> 8) & 31) * 0x800;
    int wrap = (cnt >> 13) & 1;
    int dim = 128 << (cnt >> 14);
    int o = bg == 2 ? 0x20 : 0x30;
    int32_t pa = (int16_t)IO16(o), pc = (int16_t)IO16(o + 4);
    int32_t x = x0, y = y0;
    for (int i = 0; i < 240; i++, x += pa, y += pc) {
        int tx = x >> 8, ty = y >> 8;
        if (wrap) { tx &= dim - 1; ty &= dim - 1; }
        else if (tx < 0 || ty < 0 || tx >= dim || ty >= dim) { out[i] = 0x8000; continue; }
        unsigned ma = sbase + (unsigned)((ty >> 3) * (dim >> 3) + (tx >> 3));
        unsigned tile = ma < 0x18000 ? GA.vram[ma] : 0;
        unsigned a = cbase + tile * 64 + (unsigned)((ty & 7) * 8 + (tx & 7));
        unsigned col = a < 0x18000 ? GA.vram[a] : 0;
        out[i] = col ? ga_pal(col) : 0x8000;
    }
}

static void ga_render_bitmap_bg(int mode, uint16_t *out, int32_t x0, int32_t y0)
{
    int32_t pa = (int16_t)IO16(0x20), pc = (int16_t)IO16(0x24);
    int32_t x = x0, y = y0;
    unsigned fb = (IO16(0) & 0x10) ? 0xA000 : 0;
    int w = mode == 5 ? 160 : 240, h = mode == 5 ? 128 : 160;
    for (int i = 0; i < 240; i++, x += pa, y += pc) {
        int tx = x >> 8, ty = y >> 8;
        if (tx < 0 || ty < 0 || tx >= w || ty >= h) { out[i] = 0x8000; continue; }
        if (mode == 4) {
            unsigned col = GA.vram[fb + (unsigned)(ty * 240 + tx)];
            out[i] = col ? ga_pal(col) : 0x8000;
        } else {
            unsigned a = (mode == 5 ? fb : 0) + (unsigned)(ty * w + tx) * 2;
            out[i] = (uint16_t)((GA.vram[a] | (GA.vram[a + 1] << 8)) & 0x7FFF);
        }
    }
}

static void ga_render_objs(int y, int mode)
{
    static const uint8_t dims[3][4][2] = {{{8, 8}, {16, 16}, {32, 32}, {64, 64}}, {{16, 8}, {32, 8}, {32, 16}, {64, 32}}, {{8, 16}, {8, 32}, {16, 32}, {32, 64}}};
    int one_d = (IO16(0) >> 6) & 1;
    for (int x = 0; x < 240; x++) { ga_objc[x] = 0x8000; ga_objp[x] = 4; ga_objm[x] = 0; ga_objw[x] = 0; }
    for (int i = 127; i >= 0; i--) {
        const uint8_t *oa = GA.oam + i * 8;
        unsigned a0 = (unsigned)(oa[0] | (oa[1] << 8)), a1 = (unsigned)(oa[2] | (oa[3] << 8)), a2 = (unsigned)(oa[4] | (oa[5] << 8));
        int aff = (a0 >> 8) & 1;
        if (!aff && (a0 & 0x200)) continue;
        unsigned om = (a0 >> 10) & 3;
        if (om == 3) continue;
        unsigned shape = a0 >> 14, sz = a1 >> 14;
        if (shape == 3) continue;
        int w = dims[shape][sz][0], h = dims[shape][sz][1];
        int bw = w, bh = h;
        if (aff && (a0 & 0x200)) { bw *= 2; bh *= 2; }
        int sy = (int)(a0 & 0xFF);
        if (sy >= 160) sy -= 256;
        int sx = (int)(a1 & 0x1FF);
        if (sx >= 240) sx -= 512;
        int row = y - sy;
        if (row < 0 || row >= bh) continue;
        int bpp8 = (a0 >> 13) & 1;
        unsigned tile = a2 & 0x3FF, prio = (a2 >> 10) & 3, palb = a2 >> 12;
        int32_t pa = 0, pb = 0, pc = 0, pd = 0;
        if (aff) {
            const uint8_t *pp = GA.oam + ((a1 >> 9) & 31) * 32;
            pa = (int16_t)(pp[6] | (pp[7] << 8)); pb = (int16_t)(pp[14] | (pp[15] << 8));
            pc = (int16_t)(pp[22] | (pp[23] << 8)); pd = (int16_t)(pp[30] | (pp[31] << 8));
        }
        for (int px = 0; px < bw; px++) {
            int x = sx + px;
            if (x < 0 || x >= 240) continue;
            int tx, ty;
            if (aff) {
                int dx = px - bw / 2, dy = row - bh / 2;
                tx = ((pa * dx + pb * dy) >> 8) + w / 2;
                ty = ((pc * dx + pd * dy) >> 8) + h / 2;
                if (tx < 0 || tx >= w || ty < 0 || ty >= h) continue;
            } else {
                tx = (a1 & 0x1000) ? w - 1 - px : px;
                ty = (a1 & 0x2000) ? h - 1 - row : row;
            }
            unsigned t = tile;
            if (mode >= 3 && (t & 0x3FF) < 512) continue;
            unsigned tu = bpp8 ? 2u : 1u;
            if (one_d) t += (unsigned)(ty >> 3) * (unsigned)(w >> 3) * tu + (unsigned)(tx >> 3) * tu;
            else t += (unsigned)(ty >> 3) * 32 + (unsigned)(tx >> 3) * tu;
            unsigned a, col;
            if (!bpp8) {
                a = 0x10000 + (t & 0x3FF) * 32 + (unsigned)((ty & 7) * 4 + ((tx & 7) >> 1));
                if (a >= 0x18000) continue;
                col = GA.vram[a];
                col = (tx & 1) ? col >> 4 : col & 15;
                if (!col) continue;
                col += palb * 16;
            } else {
                a = 0x10000 + (t & 0x3FF) * 32 + (unsigned)((ty & 7) * 8 + (tx & 7));
                if (a >= 0x18000) continue;
                col = GA.vram[a];
                if (!col) continue;
            }
            if (om == 2) { ga_objw[x] = 1; continue; }
            if (ga_objc[x] == 0x8000 || prio <= ga_objp[x]) {
                ga_objc[x] = ga_pal(256 + col);
                ga_objp[x] = (uint8_t)prio;
                ga_objm[x] = (uint8_t)(om == 1);
            }
        }
    }
}

static void ga_render_line(int y)
{
    uint32_t *dst = ga_fb + y * 240;
    uint16_t dc = IO16(0);
    if (dc & 0x80) { for (int x = 0; x < 240; x++) dst[x] = 0xFFFFFF; return; }
    int mode = dc & 7;
    int bgon[4] = {(dc >> 8) & 1, (dc >> 9) & 1, (dc >> 10) & 1, (dc >> 11) & 1};
    int objon = (dc >> 12) & 1;
    if (mode == 0) { for (int i = 0; i < 4; i++) if (bgon[i]) ga_render_text_bg(i, y, ga_bgl[i]); }
    else if (mode == 1) {
        for (int i = 0; i < 2; i++) if (bgon[i]) ga_render_text_bg(i, y, ga_bgl[i]);
        if (bgon[2]) ga_render_affine_bg(2, ga_bgl[2], GA.bg2x, GA.bg2y);
        bgon[3] = 0;
    } else if (mode == 2) {
        bgon[0] = bgon[1] = 0;
        if (bgon[2]) ga_render_affine_bg(2, ga_bgl[2], GA.bg2x, GA.bg2y);
        if (bgon[3]) ga_render_affine_bg(3, ga_bgl[3], GA.bg3x, GA.bg3y);
    } else if (mode >= 3 && mode <= 5) {
        bgon[0] = bgon[1] = bgon[3] = 0;
        if (bgon[2]) ga_render_bitmap_bg(mode, ga_bgl[2], GA.bg2x, GA.bg2y);
    } else bgon[0] = bgon[1] = bgon[2] = bgon[3] = 0;
    if (objon) ga_render_objs(y, mode);
    uint16_t winin = IO16(0x48), winout = IO16(0x4A), bld = IO16(0x50), alpha = IO16(0x52), bldy = IO16(0x54);
    int win0 = (dc >> 13) & 1, win1 = (dc >> 14) & 1, winobj = (dc >> 15) & 1, anywin = win0 | win1 | winobj;
    int w0x1 = IO16(0x40) >> 8, w0x2 = IO16(0x40) & 0xFF, w1x1 = IO16(0x42) >> 8, w1x2 = IO16(0x42) & 0xFF;
    int w0y1 = IO16(0x44) >> 8, w0y2 = IO16(0x44) & 0xFF, w1y1 = IO16(0x46) >> 8, w1y2 = IO16(0x46) & 0xFF;
    if (w0x2 > 240 || w0x1 > w0x2) w0x2 = 240;
    if (w1x2 > 240 || w1x1 > w1x2) w1x2 = 240;
    int in0 = win0 && (w0y1 <= w0y2 ? (y >= w0y1 && y < w0y2) : (y >= w0y1 || y < w0y2));
    int in1 = win1 && (w1y1 <= w1y2 ? (y >= w1y1 && y < w1y2) : (y >= w1y1 || y < w1y2));
    int eva = alpha & 31, evb = (alpha >> 8) & 31, evy = bldy & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (evy > 16) evy = 16;
    int bmode = (bld >> 6) & 3;
    unsigned bdrop = ga_pal(0);
    unsigned prio_bg[4];
    for (int i = 0; i < 4; i++) prio_bg[i] = IO16(0x08 + 2 * i) & 3;
    for (int x = 0; x < 240; x++) {
        unsigned ctl = 0x3F;
        if (anywin) {
            if (in0 && x >= w0x1 && x < w0x2) ctl = winin & 0x3F;
            else if (in1 && x >= w1x1 && x < w1x2) ctl = (winin >> 8) & 0x3F;
            else if (winobj && ga_objw[x] && objon) ctl = (winout >> 8) & 0x3F;
            else ctl = winout & 0x3F;
        }
        unsigned c1 = bdrop, c2 = bdrop;
        int l1 = 5, l2 = 5, found = 0;
        int semi = 0;
        for (int p = 0; p < 4 && found < 2; p++) {
            if (objon && (ctl & 0x10) && ga_objc[x] != 0x8000 && ga_objp[x] == p) {
                if (!found) { c1 = ga_objc[x]; l1 = 4; semi = ga_objm[x]; } else { c2 = ga_objc[x]; l2 = 4; }
                found++;
                if (found == 2) break;
            }
            for (int b = 0; b < 4 && found < 2; b++) {
                if (!bgon[b] || !(ctl & (1u << b)) || prio_bg[b] != (unsigned)p || ga_bgl[b][x] == 0x8000) continue;
                if (!found) { c1 = ga_bgl[b][x]; l1 = b; } else { c2 = ga_bgl[b][x]; l2 = b; }
                found++;
            }
        }
        unsigned c = c1;
        if (ctl & 0x20) {
            int t1 = (bld >> l1) & 1, t2 = (bld >> (8 + l2)) & 1;
            if (l1 == 4 && semi && t2) {
                c = 0;
                for (int s = 0; s < 15; s += 5) { unsigned v = ((c1 >> s) & 31) * (unsigned)eva + ((c2 >> s) & 31) * (unsigned)evb; v >>= 4; if (v > 31) v = 31; c |= v << s; }
            } else if (t1 && bmode == 1 && t2) {
                c = 0;
                for (int s = 0; s < 15; s += 5) { unsigned v = ((c1 >> s) & 31) * (unsigned)eva + ((c2 >> s) & 31) * (unsigned)evb; v >>= 4; if (v > 31) v = 31; c |= v << s; }
            } else if (t1 && bmode == 2) {
                c = 0;
                for (int s = 0; s < 15; s += 5) { unsigned v = (c1 >> s) & 31; v += ((31 - v) * (unsigned)evy) >> 4; c |= v << s; }
            } else if (t1 && bmode == 3) {
                c = 0;
                for (int s = 0; s < 15; s += 5) { unsigned v = (c1 >> s) & 31; v -= (v * (unsigned)evy) >> 4; c |= v << s; }
            }
        }
        unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
        dst[x] = ((uint32_t)((r << 3) | (r >> 2)) << 16) | ((uint32_t)((g << 3) | (g >> 2)) << 8) | ((b << 3) | (b >> 2));
    }
}

/* ---- interrupts, timers, DMA, sound ------------------------------------ */
static void ga_dma_run(int ch, int fifo);
static void ga_fifo_tick(int f);

static void ga_timer_overflow(int i)
{
    GaTimer *t = &GA.tm[i];
    t->counter = t->reload;
    if (t->ctl & 0x40) GA.iflag |= (uint16_t)(1u << (3 + i));
    if (i < 2) {
        uint16_t sh = IO16(0x82);
        if (((sh >> 10) & 1) == (unsigned)i) ga_fifo_tick(0);
        if (((sh >> 14) & 1) == (unsigned)i) ga_fifo_tick(1);
    }
    if (i < 3) {
        GaTimer *nx = &GA.tm[i + 1];
        if (nx->on && (nx->ctl & 4)) { if (++nx->counter == 0) ga_timer_overflow(i + 1); }
    }
}

static void ga_timers_step(int n)
{
    static const int per[4] = {1, 64, 256, 1024};
    for (int i = 0; i < 4; i++) {
        GaTimer *t = &GA.tm[i];
        if (!t->on || (i > 0 && (t->ctl & 4))) continue;
        int p = per[t->ctl & 3];
        t->acc += (uint32_t)n;
        while (t->acc >= (uint32_t)p) {
            t->acc -= (uint32_t)p;
            if (++t->counter == 0) ga_timer_overflow(i);
        }
    }
}

static void ga_fifo_tick(int f)
{
    if (GA.fifo_n[f]) {
        GA.fifo_cur[f] = (int8_t)GA.fifo[f][GA.fifo_rd[f]];
        GA.fifo_rd[f] = (uint8_t)((GA.fifo_rd[f] + 1) & 31);
        GA.fifo_n[f]--;
    }
    if (GA.fifo_n[f] <= 16) {
        uint32_t fa = 0x040000A0u + (uint32_t)f * 4;
        for (int ch = 1; ch <= 2; ch++) {
            GaDma *d = &GA.dma[ch];
            if (d->on && ((d->ctl >> 12) & 3) == 3 && (d->dad & 0x0FFFFFFC) == (fa & 0x0FFFFFFC)) ga_dma_run(ch, 1);
        }
    }
}

static void ga_fifo_push(int f, uint8_t v)
{
    if (GA.fifo_n[f] < 32) { GA.fifo[f][(GA.fifo_rd[f] + GA.fifo_n[f]) & 31] = v; GA.fifo_n[f]++; }
}

static void ga_dma_start(int ch)
{
    GaDma *d = &GA.dma[ch];
    const uint8_t *r = GA.io + 0xB0 + ch * 12;
    d->sad = (uint32_t)(r[0] | (r[1] << 8) | (r[2] << 16) | ((uint32_t)r[3] << 24)) & (ch == 0 ? 0x07FFFFFFu : 0x0FFFFFFFu);
    d->dad = (uint32_t)(r[4] | (r[5] << 8) | (r[6] << 16) | ((uint32_t)r[7] << 24)) & (ch == 3 ? 0x0FFFFFFFu : 0x07FFFFFFu);
    d->cnt = (uint16_t)(r[8] | (r[9] << 8));
    d->isrc = d->sad; d->idst = d->dad;
    d->icnt = d->cnt ? d->cnt : (ch == 3 ? 0x10000u : 0x4000u);
    if (ch != 3) d->icnt &= 0x3FFF;
    if (((d->ctl >> 12) & 3) == 0) ga_dma_run(ch, 0);
}

static void ga_dma_run(int ch, int fifo)
{
    GaDma *d = &GA.dma[ch];
    uint16_t ctl = d->ctl;
    int w32 = (ctl >> 10) & 1;
    uint32_t n = d->icnt;
    int dstc = (ctl >> 5) & 3, srcc = (ctl >> 7) & 3;
    if (fifo) { n = 4; w32 = 1; dstc = 2; }
    uint32_t src = d->isrc, dst = d->idst;
    int step = w32 ? 4 : 2;
    int ee = ga_save_type == 4 && (dst >> 24) == 13;
    GA.icyc += 2;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t v;
        ga_cost(src, w32 ? 2 : 1, i != 0);
        if (src < 0x02000000u) v = w32 ? GA.openbus : (GA.openbus & 0xFFFF);
        else v = w32 ? ga_rd32(src) : ga_rd16(src);
        ga_cost(dst, w32 ? 2 : 1, i != 0);
        if (w32) ga_wr32(dst, v); else ga_wr16(dst, v);
        if (srcc == 1) src -= (uint32_t)step; else if (srcc != 2) src += (uint32_t)step;
        if (dstc == 1) dst -= (uint32_t)step; else if (dstc != 2) dst += (uint32_t)step;
    }
    if (ee) ga_ee_dma_end(1);
    d->isrc = src; d->idst = dst;
    if (ctl & 0x4000) GA.iflag |= (uint16_t)(1u << (8 + ch));
    if (!fifo && (!(ctl & 0x200) || ((ctl >> 12) & 3) == 0)) {
        d->on = 0;
        d->ctl &= (uint16_t)~0x8000;
        GA.io[0xB0 + ch * 12 + 11] &= 0x7F;
    } else if (!fifo) {
        d->icnt = d->cnt ? d->cnt : (ch == 3 ? 0x10000u : 0x4000u);
        if (ch != 3) d->icnt &= 0x3FFF;
        if (dstc == 3) d->idst = d->dad;
    }
}

static void ga_dma_trigger(int timing)
{
    for (int ch = 0; ch < 4; ch++) {
        GaDma *d = &GA.dma[ch];
        if (d->on && ((d->ctl >> 12) & 3) == timing) ga_dma_run(ch, 0);
    }
}

static int ga_keys(void)                       /* KEYINPUT bits: pressed = 1 */
{
    unsigned p0 = pad_cur(0), p1 = pad_cur(1);
    unsigned k = 0;
    if (p0 & BTN_A) k |= 1;
    if (p0 & BTN_B) k |= 2;
    if (p0 & BTN_SELECT) k |= 4;
    if (p0 & BTN_START) k |= 8;
    if (p0 & BTN_RIGHT) k |= 16;
    if (p0 & BTN_LEFT) k |= 32;
    if (p0 & BTN_UP) k |= 64;
    if (p0 & BTN_DOWN) k |= 128;
    if (p1 & BTN_B) k |= 256;                  /* R */
    if (p1 & BTN_A) k |= 512;                  /* L */
    if ((k & 0x30) == 0x30) k &= ~0x30u;       /* the d-pad cannot be pushed in opposite directions */
    if ((k & 0xC0) == 0xC0) k &= ~0xC0u;
    return (int)k;
}

static void ga_set_ref(int bg, int y_axis)
{
    int o = bg == 2 ? 0x28 : 0x38;
    if (y_axis) o += 4;
    uint32_t v = (uint32_t)(GA.io[o] | (GA.io[o + 1] << 8) | (GA.io[o + 2] << 16) | ((uint32_t)GA.io[o + 3] << 24));
    int32_t s = (int32_t)(v << 4) >> 4;
    if (bg == 2) { if (y_axis) GA.bg2y = s; else GA.bg2x = s; }
    else { if (y_axis) GA.bg3y = s; else GA.bg3x = s; }
}

static uint32_t ga_io_rd16(uint32_t off)
{
    switch (off) {
    case 0x04: return (uint32_t)((IO16(4) & 0xFF38) | (GA.vblank_flag ? 1 : 0) | (GA.hblank ? 2 : 0) | (GA.vmatch ? 4 : 0));
    case 0x06: return GA.vcount;
    case 0x100: return GA.tm[0].counter;
    case 0x104: return GA.tm[1].counter;
    case 0x108: return GA.tm[2].counter;
    case 0x10C: return GA.tm[3].counter;
    case 0x130: return (uint32_t)(~ga_keys() & 0x3FF);
    case 0x200: return GA.ie;
    case 0x202: return GA.iflag;
    case 0x204: return GA.waitcnt;
    case 0x208: return GA.ime;
    case 0x300: return GA.postflg;
    case 0x84: {
        uint32_t v = IO16(0x84) & 0x80;
        for (int i = 0; i < 4; i++) if (GA.ch_on[i]) v |= 1u << i;
        return v;
    }
    case 0x90: case 0x92: case 0x94: case 0x96: case 0x98: case 0x9A: case 0x9C: case 0x9E: {
        int b = !((IO16(0x70) >> 6) & 1);
        return (uint32_t)(GA.wave[b][off - 0x90] | (GA.wave[b][off - 0x90 + 1] << 8));
    }
    default: break;
    }
    if ((off >= 0x10 && off < 0x4C) || off == 0x4C || off == 0x54 || (off >= 0xB0 && off < 0xDE && ((off - 0xB0) % 12) < 10) || off >= 0x400) return 0;
    if (off >= 0xA0 && off < 0xA8) return 0;
    return IO16(off);
}

static void ga_io_wr8(uint32_t off, uint8_t v);
static void ga_io_wr16(uint32_t off, uint16_t v)
{
    switch (off) {
    case 0x04: GA.io[4] = (uint8_t)((GA.io[4] & 7) | (v & 0x38)); GA.io[5] = (uint8_t)(v >> 8); return;
    case 0x06: return;
    case 0x130: return;
    case 0x200: GA.ie = v & 0x3FFF; return;
    case 0x202: GA.iflag &= (uint16_t)~v; return;
    case 0x204: GA.waitcnt = v & 0x7FFF; ga_build_waits(); return;
    case 0x208: GA.ime = v & 1; return;
    case 0x300: GA.postflg = (uint8_t)v; ga_io_wr8(0x301, (uint8_t)(v >> 8)); return;
    case 0xA0: case 0xA2: ga_fifo_push(0, (uint8_t)v); ga_fifo_push(0, (uint8_t)(v >> 8)); return;
    case 0xA4: case 0xA6: ga_fifo_push(1, (uint8_t)v); ga_fifo_push(1, (uint8_t)(v >> 8)); return;
    case 0x82:
        GA.io[off] = (uint8_t)v; GA.io[off + 1] = (uint8_t)(v >> 8);
        if (v & 0x800) { GA.fifo_n[0] = GA.fifo_rd[0] = 0; GA.fifo_cur[0] = 0; }
        if (v & 0x8000) { GA.fifo_n[1] = GA.fifo_rd[1] = 0; GA.fifo_cur[1] = 0; }
        return;
    case 0x90: case 0x92: case 0x94: case 0x96: case 0x98: case 0x9A: case 0x9C: case 0x9E: {
        int b = !((IO16(0x70) >> 6) & 1);
        GA.wave[b][off - 0x90] = (uint8_t)v; GA.wave[b][off - 0x90 + 1] = (uint8_t)(v >> 8);
        return;
    }
    default: break;
    }
    GA.io[off] = (uint8_t)v;
    GA.io[off + 1] = (uint8_t)(v >> 8);
    if (off >= 0x28 && off <= 0x3F) {
        if (off == 0x28 || off == 0x2A) ga_set_ref(2, 0);
        else if (off == 0x2C || off == 0x2E) ga_set_ref(2, 1);
        else if (off == 0x38 || off == 0x3A) ga_set_ref(3, 0);
        else if (off == 0x3C || off == 0x3E) ga_set_ref(3, 1);
        return;
    }
    if (off >= 0xB0 && off < 0xE0 && ((off - 0xB0) % 12) == 10) {
        int ch = (int)(off - 0xB0) / 12;
        GaDma *d = &GA.dma[ch];
        int was = d->on;
        d->ctl = v;
        d->on = (v >> 15) & 1;
        if (d->on && !was) ga_dma_start(ch);
        return;
    }
    if (off >= 0x100 && off <= 0x10E) {
        int i = (int)(off - 0x100) / 4;
        GaTimer *t = &GA.tm[i];
        if (!(off & 2)) t->reload = v;
        else {
            int was = t->on;
            t->ctl = v;
            t->on = (v >> 7) & 1;
            if (t->on && !was) { t->counter = t->reload; t->acc = 0; }
        }
        return;
    }
    if (off == 0x132) { GA.keycnt = v; return; }
    if (off >= 0x60 && off <= 0x7E) {                         /* PSG trigger bits */
        if (off == 0x64 && (v & 0x8000)) { GA.ch_on[0] = 1; GA.ph[0] = 0; GA.ch_vol[0] = (IO16(0x62) >> 12) & 15; GA.ch_env_cnt[0] = (IO16(0x62) >> 8) & 7; GA.ch_len_cnt[0] = 64 - (IO16(0x62) & 63); GA.sw_shadow = v & 0x7FF; GA.sw_cnt = (IO16(0x60) >> 4) & 7; }
        if (off == 0x6C && (v & 0x8000)) { GA.ch_on[1] = 1; GA.ph[1] = 0; GA.ch_vol[1] = (IO16(0x68) >> 12) & 15; GA.ch_env_cnt[1] = (IO16(0x68) >> 8) & 7; GA.ch_len_cnt[1] = 64 - (IO16(0x68) & 63); }
        if (off == 0x74 && (v & 0x8000)) { GA.ch_on[2] = (IO16(0x70) >> 7) & 1; GA.ph[2] = 0; GA.ch_len_cnt[2] = 256 - (IO16(0x72) & 255); }
        if (off == 0x7C && (v & 0x8000)) { GA.ch_on[3] = 1; GA.ch_vol[3] = (IO16(0x78) >> 12) & 15; GA.ch_env_cnt[3] = (IO16(0x78) >> 8) & 7; GA.ch_len_cnt[3] = 64 - (IO16(0x78) & 63); GA.lfsr = 0x7FFF; GA.lfsr_ph = 0; }
        if (off == 0x70) { if (!((v >> 7) & 1)) GA.ch_on[2] = 0; }
    }
}

static void ga_io_wr8(uint32_t off, uint8_t v)
{
    if (off == 0x301) { if (v & 0x80) GA.stopped = 1; else GA.halted = 1; return; }
    if (off == 0x300) { GA.postflg = v; return; }
    if (off >= 0xA0 && off < 0xA8) { ga_fifo_push(off < 0xA4 ? 0 : 1, v); return; }
    if ((off & ~1u) == 0x202) { GA.iflag &= (uint16_t)~((unsigned)v << ((off & 1) * 8)); return; }
    if ((off & ~1u) == 0x04 && !(off & 1)) { GA.io[4] = (uint8_t)((GA.io[4] & 7) | (v & 0x38)); return; }
    if ((off & ~1u) == 0x06 || off >= 0x400) return;
    uint32_t base = off & ~1u;
    uint16_t cur;
    if (base == 0x200) cur = GA.ie; else if (base == 0x204) cur = GA.waitcnt; else if (base == 0x208) cur = GA.ime;
    else if (base >= 0x100 && base <= 0x10E && !(base & 2)) cur = GA.tm[(base - 0x100) / 4].reload;
    else if (base >= 0x100 && base <= 0x10E) cur = GA.tm[(base - 0x100) / 4].ctl;
    else if (base >= 0xB0 && base < 0xE0 && ((base - 0xB0) % 12) == 10) cur = GA.dma[(base - 0xB0) / 12].ctl;
    else cur = IO16(base);
    cur = (uint16_t)((cur & ~(0xFFu << ((off & 1) * 8))) | ((unsigned)v << ((off & 1) * 8)));
    ga_io_wr16(base, cur);
}

/* ---- sound -------------------------------------------------------------- */
static void ga_psg_frame_step(void)
{
    GA.fs_step = (uint8_t)((GA.fs_step + 1) & 7);
    int st = GA.fs_step;
    if (!(st & 1)) {                                            /* 256 Hz length */
        static const int lo[4] = {0x64, 0x6C, 0x74, 0x7C};
        for (int i = 0; i < 4; i++) {
            if (GA.ch_on[i] && (IO16(lo[i]) & 0x4000) && GA.ch_len_cnt[i] && --GA.ch_len_cnt[i] == 0) GA.ch_on[i] = 0;
        }
    }
    if (st == 2 || st == 6) {                                   /* 128 Hz sweep */
        uint16_t sw = IO16(0x60);
        int period = (sw >> 4) & 7, shift = sw & 7;
        if (GA.ch_on[0] && period) {
            if (GA.sw_cnt) GA.sw_cnt--;
            if (!GA.sw_cnt) {
                GA.sw_cnt = (uint32_t)period;
                int delta = GA.sw_shadow >> shift;
                int nf = (sw & 8) ? GA.sw_shadow - delta : GA.sw_shadow + delta;
                if (nf > 2047) GA.ch_on[0] = 0;
                else if (shift) { GA.sw_shadow = (uint16_t)nf; GA.io[0x64] = (uint8_t)nf; GA.io[0x65] = (uint8_t)((GA.io[0x65] & 0xF8) | (nf >> 8)); }
            }
        }
    }
    if (st == 7) {                                              /* 64 Hz envelope */
        static const int er[3] = {0x62, 0x68, 0x78};
        static const int ci[3] = {0, 1, 3};
        for (int k = 0; k < 3; k++) {
            int i = ci[k];
            uint16_t e = IO16(er[k]);
            int period = (e >> 8) & 7;
            if (!GA.ch_on[i] || !period) continue;
            if (GA.ch_env_cnt[i]) GA.ch_env_cnt[i]--;
            if (!GA.ch_env_cnt[i]) {
                GA.ch_env_cnt[i] = (uint8_t)period;
                if ((e & 0x800) && GA.ch_vol[i] < 15) GA.ch_vol[i]++;
                else if (!(e & 0x800) && GA.ch_vol[i] > 0) GA.ch_vol[i]--;
            }
        }
    }
}

static double ga_mix_sample(void)
{
    uint16_t cx = IO16(0x84), cl = IO16(0x80), ch = IO16(0x82);
    if (!(cx & 0x80)) return 0;
    double ar = 1.0 / audio_rate;
    double out[4] = {0, 0, 0, 0};
    static const int dutyt[4] = {1, 2, 4, 6};                  /* high steps out of 8 */
    static const int fr[2] = {0x64, 0x6C}, cr[2] = {0x62, 0x68};
    for (int i = 0; i < 2; i++) {
        double hz = 131072.0 / (2048 - (IO16(fr[i]) & 2047));
        GA.ph[i] += hz * ar * 8; if (GA.ph[i] >= 8) GA.ph[i] -= 8 * (int)(GA.ph[i] / 8);
        if (GA.ch_on[i] && ((IO16(cr[i]) >> 11) & 0) == 0) out[i] = ((int)GA.ph[i] < dutyt[(IO16(cr[i]) >> 6) & 3]) ? GA.ch_vol[i] : 0;
    }
    {
        uint16_t w = IO16(0x70);
        double hz = 65536.0 / (2048 - (IO16(0x74) & 2047));
        GA.ph[2] += hz * ar * 32; if (GA.ph[2] >= 32) GA.ph[2] -= 32 * (int)(GA.ph[2] / 32);
        if (GA.ch_on[2]) {
            int idx = (int)GA.ph[2], bank = (w >> 6) & 1;
            if (w & 0x20) idx = (int)(GA.ph[2] * 2) & 63, bank = idx >= 32 ? 1 - bank : bank;
            int b = GA.wave[bank][(idx & 31) >> 1];
            int s = (idx & 1) ? (b & 15) : (b >> 4);
            uint16_t vh = IO16(0x72);
            int vol = (vh >> 13) & 3;
            if (vh & 0x8000) s = s * 3 / 4;
            else s = vol == 0 ? 0 : vol == 1 ? s : vol == 2 ? s / 2 : s / 4;
            out[2] = s;
        }
    }
    {
        uint16_t nz = IO16(0x7C);
        int r = nz & 7, sft = (nz >> 4) & 15;
        double hz = 524288.0 / (r ? r : 0.5) / (double)(1 << (sft + 1));
        GA.lfsr_ph += hz * ar;
        while (GA.lfsr_ph >= 1) {
            GA.lfsr_ph -= 1;
            unsigned x = (GA.lfsr ^ (GA.lfsr >> 1)) & 1;
            GA.lfsr = (uint16_t)((GA.lfsr >> 1) | (x << 14));
            if (nz & 8) GA.lfsr = (uint16_t)((GA.lfsr & ~0x40u) | (x << 6));
        }
        if (GA.ch_on[3]) out[3] = (GA.lfsr & 1) ? 0 : GA.ch_vol[3];
    }
    double l = 0, rr = 0;
    for (int i = 0; i < 4; i++) {
        if (cl & (0x1000 << i)) l += out[i];
        if (cl & (0x0100 << i)) rr += out[i];
    }
    l *= (double)(((cl >> 4) & 7) + 1) / 8.0;
    rr *= (double)((cl & 7) + 1) / 8.0;
    double pv = (ch & 3) == 0 ? 0.25 : (ch & 3) == 1 ? 0.5 : 1.0;
    double sl = l * pv / 60.0, sr = rr * pv / 60.0;
    for (int f = 0; f < 2; f++) {
        double v = GA.fifo_cur[f] / 128.0 * ((ch >> (2 + f)) & 1 ? 1.0 : 0.5);
        if (ch & (0x200 << (f * 4))) sl += v;
        if (ch & (0x100 << (f * 4))) sr += v;
    }
    return (sl + sr) * 0.5;
}

static void ga_snd_step(int n)
{
    GA.fs_cnt += n;
    while (GA.fs_cnt >= 32768) { GA.fs_cnt -= 32768; ga_psg_frame_step(); }
    if (!audio_on) return;
    GA.snd_phase += (double)n * audio_rate;
    while (GA.snd_phase >= GA_CLK) {
        GA.snd_phase -= GA_CLK;
        double in = ga_mix_sample();
        double o = in - GA.hp_in + 0.996 * GA.hp_out;
        GA.hp_in = in; GA.hp_out = o;
        double v = o * 14000.0;
        audio_emit((int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
    }
}

/* ---- scheduler ------------------------------------------------------------ */
static int ga_key_irq_prev;

static void ga_line_start(void)
{
    GA.hblank = 0;
    uint16_t ds = IO16(4);
    GA.vmatch = (unsigned)(ds >> 8) == GA.vcount;
    if (GA.vmatch && (ds & 0x20)) GA.iflag |= 4;
    if (GA.vcount == 160) {
        GA.vblank_flag = 1;
        if (ds & 8) GA.iflag |= 1;
        ga_dma_trigger(1);
        frame_ready = 1;
        GA.frame++;
    }
    if (GA.vcount == 227) GA.vblank_flag = 0;
    if (GA.vcount == 0) { ga_set_ref(2, 0); ga_set_ref(2, 1); ga_set_ref(3, 0); ga_set_ref(3, 1); }
    if (GA.keycnt & 0x4000) {                                    /* keypad interrupt */
        int k = ga_keys(), sel = GA.keycnt & 0x3FF;
        int cond = (GA.keycnt & 0x8000) ? (sel && (k & sel) == sel) : (k & sel) != 0;
        if (cond && !ga_key_irq_prev) GA.iflag |= 0x1000;
        ga_key_irq_prev = cond;
    } else ga_key_irq_prev = 0;
}

static void ga_advance(int n)
{
    GA.cycles += (uint64_t)n;
    ga_timers_step(n);
    ga_snd_step(n);
    GA.lcyc += n;
    for (;;) {
        if (!GA.hblank && GA.lcyc >= 960) {
            GA.hblank = 1;
            if (GA.vcount < 160) {
                ga_render_line(GA.vcount);
                GA.bg2x += (int16_t)IO16(0x22); GA.bg2y += (int16_t)IO16(0x26);
                GA.bg3x += (int16_t)IO16(0x32); GA.bg3y += (int16_t)IO16(0x36);
                ga_dma_trigger(2);
            }
            if (IO16(4) & 0x10) GA.iflag |= 2;
        }
        if (GA.lcyc >= 1232) {
            GA.lcyc -= 1232;
            GA.vcount = (uint16_t)((GA.vcount + 1) % 228);
            ga_line_start();
        } else break;
    }
}

static void ga_run_cycles(void)                                  /* feeds the cycles of the last instruction (and DMA) into the clock */
{
    while (GA.icyc > 0) { int c = GA.icyc; GA.icyc = 0; ga_advance(c); }
}

static void ga_check_irq(void)
{
    if ((GA.ie & GA.iflag) && (GA.halted)) GA.halted = 0;
    if (GA.ime && (GA.ie & GA.iflag) && !(GA.cpsr & GA_I)) {
        GA.halted = 0;
        GA.icyc = 0;
        ga_exception(0x12, 0x18, GA.r[15] + 4);
        ga_run_cycles();
    }
}

static void ga_frame(void)
{
    uint64_t start = GA.cycles;
    frame_ready = 0;
    while (!frame_ready && GA.cycles - start < (uint64_t)GA_FRAME_CYC * 2) {
        if (GA.halted || GA.stopped) {
            int c = 1232 - GA.lcyc;
            if (c < 1) c = 1;
            if (c > 64) c = 64;
            ga_advance(c);
            if (GA.stopped && (ga_keys() & (GA.keycnt & 0x3FF)) && (GA.keycnt & 0x4000)) GA.stopped = 0;
            if (GA.ie & GA.iflag) GA.halted = 0;
        } else {
            ga_cpu_step();
            ga_run_cycles();
        }
        ga_check_irq();
    }
}

static void ga_power(void)
{
    memset(&GA, 0, sizeof GA);
    memset(GA.save, 0xFF, sizeof GA.save);
    ga_key_irq_prev = 0;
    GA.cpsr = 0xD3;                                  /* supervisor mode, IRQ and FIQ masked, ARM state */
    GA.r[13] = GA.r[14] = 0;
    GA.waitcnt = 0;
    ga_build_waits();
    GA.fifo_n[0] = GA.fifo_n[1] = 0;
    GA.lfsr = 0x7FFF;
    GA.vcount = 0;
    ga_set_ref(2, 0);
    if (!ga_bios_loaded) die("the Game Boy Advance needs its BIOS (-bios gba_bios.bin)");
}

static void sram_setup(const char *opt)
{
    if (machine == MACH_GBA) { sram_ptr = GA.save; sram_size = ga_save_type == 0 ? 0 : ga_save_type == 1 ? 32768 : ga_save_type == 2 ? 65536 : ga_save_type == 3 ? 131072 : 8192; }
    else if (machine == MACH_GB) { sram_ptr = G.cram; sram_size = gb_cram_size; }
    else { sram_ptr = S.prg_ram; sram_size = nes_ram_size; }
    if (opt && !strcmp(opt, "none")) return;
    if (!opt && !hdr_battery) return;
    if (!sram_size) { logmsg("note: this cartridge has no RAM, nothing to save"); return; }
    if (opt) snprintf(sram_path, sizeof sram_path, "%s", opt);
    else {
        char dir[1024], base[1024];
        snprintf(dir, sizeof dir, "%s", rom_path);
        char *sl = strrchr(dir, '/');
        const char *bn = sl ? sl + 1 : dir;
        snprintf(base, sizeof base, "%s", bn);
        char *dot = strrchr(base, '.');
        if (dot && dot != base) *dot = 0;
        if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
        if (access(dir, W_OK)) snprintf(dir, sizeof dir, ".");
        snprintf(sram_path, sizeof sram_path, "%s/%s.sav", dir, base);
    }
    sram_enabled = 1;
    FILE *f = fopen(sram_path, "rb");
    if (f) {
        size_t n = fread(sram_ptr, 1, sram_size, f);
        fclose(f);
        logmsg("loaded %zu bytes of battery RAM from %s", n, sram_path);
        if (n != sram_size) logmsg("warning: %s holds %zu bytes but this cartridge has %zu bytes of RAM", sram_path, n, sram_size);
    } else logmsg("battery RAM will be saved to %s", sram_path);
    memcpy(sram_last, sram_ptr, sram_size);
}

/* ------------------------------------------------------------------ */
/* Runtime control                                                      */
/* ------------------------------------------------------------------ */
/* NES: 1789773 Hz / 29780.5 cycles per frame = 60.0988 fps; Game Boy: 4194304 Hz / 70224 = 59.7275 fps (see g_frame_ns) */
static volatile sig_atomic_t g_quit;
static int running = 1;
static double speed = 1.0; /* 0 = unthrottled */
static uint64_t next_frame_ns;

static void run_one_frame(void)
{
    if (machine == MACH_GBA) ga_frame();
    else if (machine == MACH_GB) gb_frame();
    else {
        frame_ready = 0;
        if (mapper_desk && nd_id[ND_MIDI][0]) midi_poll();
        while (!frame_ready) cpu_step();
        if (mapper_desk && D.menu_req) console_power();        /* "return to menu": Desk boots again */
    }
    holds_tick();
    host_frames++;
    recompute_pad_host();
    audio_flush();
}

static void set_running(int r)
{
    running = r;
    next_frame_ns = now_ns();
}

static void hotkey(int which)
{
    char err[1200];
    if (which == HK_SAVE) {
        if (do_savevm("quick", err, sizeof err)) logmsg("quick save failed: %s", err);
        else logmsg("saved state 'quick'");
    } else if (which == HK_LOAD) {
        if (do_loadvm("quick", err, sizeof err)) logmsg("quick load failed: %s", err);
        else logmsg("loaded state 'quick'");
    } else {
        set_running(!running);
        logmsg(running ? "resumed" : "paused");
    }
}

/* ------------------------------------------------------------------ */
/* Monitor (QEMU HMP flavoured)                                         */
/* ------------------------------------------------------------------ */
typedef struct Mon {
    int fd, ofd, stdio, iac, len;
    char line[1024];
} Mon;
#define MAX_MON 16
static Mon *mons[MAX_MON];
typedef struct { int fd; char path[200]; } MonListen;
static MonListen mlis[8];
static int nmlis;

static void mon_raw(Mon *m, const char *s, size_t n)
{
    size_t off = 0;
    int tries = 0;
    while (off < n) {
        ssize_t w = write(m->ofd, s + off, n - off);
        if (w < 0) {
            if ((errno == EAGAIN || errno == EINTR) && tries < 50) {
                struct pollfd p = {m->ofd, POLLOUT, 0};
                poll(&p, 1, 100);
                tries++;
                continue;
            }
            return;
        }
        off += (size_t)w;
    }
}

static void mon_printf(Mon *m, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void mon_printf(Mon *m, const char *fmt, ...)
{
    char buf[16384];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof buf) n = sizeof buf - 1;
    if (m->stdio) { mon_raw(m, buf, (size_t)n); return; }
    static char out[2 * 16384];
    size_t o = 0;
    for (int i = 0; i < n; i++) {
        if (buf[i] == '\n') out[o++] = '\r';
        out[o++] = buf[i];
    }
    mon_raw(m, out, o);
}

static void mon_close(Mon *m)
{
    for (int i = 0; i < MAX_MON; i++) if (mons[i] == m) mons[i] = NULL;
    if (!m->stdio) close(m->fd);
    free(m);
}

static const char *btn_str(uint8_t mask, char *buf, size_t n)
{
    buf[0] = 0;
    if (!mask) { snprintf(buf, n, "-"); return buf; }
    for (int i = 0; i < NBTN; i++)
        if (mask & btn_names[i].m) {
            if (buf[0]) strncat(buf, ",", n - strlen(buf) - 1);
            strncat(buf, btn_names[i].n, n - strlen(buf) - 1);
        }
    return buf;
}

static int parse_num(const char *s, unsigned long *out)
{
    char *end;
    if (*s == '$') s++, *out = strtoul(s, &end, 16);
    else *out = strtoul(s, &end, 0);
    return (end == s || *end) ? -1 : 0;
}

static void fmt_clock(uint64_t frames, char *buf, size_t n)
{
    double sec = (double)frames / g_fps;
    int h = (int)(sec / 3600), mi = (int)(sec / 60) % 60;
    double s = sec - h * 3600 - mi * 60;
    snprintf(buf, n, "%02d:%02d:%06.3f", h, mi, s);
}

static void mon_help(Mon *m)
{
    mon_printf(m,
        "help|? [cmd]                 show this help\n"
        "info status|registers|cpus|ppu|cart|bios|mappers|joypad|zapper|qtree|keys|snapshots|audio|sram|vnc|block|name|version\n"
        "stop                         pause emulation\n"
        "cont|c                       resume emulation\n"
        "step [n]                     run n frames (default 1), works while paused\n"
        "speed <factor|max>           set emulation speed (1 = real time)\n"
        "system_reset                 power-cycle the console (battery RAM is kept)\nsramsave                     write battery RAM to its .sav file now\n"
        "savevm [tag]                 save the full machine state as a snapshot\n"
        "loadvm <tag|id>              restore a snapshot\n"
        "delvm <tag|id>               delete a snapshot\n"
        "type <text>                  type a line on the NESPC keyboard\n"
        "midi <note> [velocity]       NESPC MIDI note on (velocity 0 = off)\n"
        "sendkey <keys> [ms]          press buttons, e.g. sendkey right-b 500 or p2.a\n"
        "device_add <driver>[,prop=val...]  plug in a device, e.g. device_add zapper-light-gun,id=zap0,port=2\n"
        "device_del <id>              unplug a device\n"
        "zapper_aim [id] <x> <y>|off  aim the light gun at NES pixel x,y (0..255, 0..239) or away from the screen\n"
        "zapper_fire [id] [ms]        pull the light gun trigger for ms (default 100)\n"
        "screendump <file>            save the screen as PNG (or .ppm)\n"
        "x /Nfs <addr>                examine CPU memory (f = x d u c, s = b h w)\n"
        "xp /Nfs <addr>               examine PPU memory (VRAM, palette)\n"
        "memsave <addr> <len> <file>  dump CPU memory to a file\n"
        "pmemsave <addr> <len> <file> dump PPU memory to a file\n"
        "poke <addr> <value>          write a byte to CPU memory\n"
        "quit|q|system_powerdown      exit VNES\n");
}


/* info qtree: the device tree of the machine that is actually running */
static void qtree_dev(Mon *m, int depth, const char *driver, const char *id)
{
    mon_printf(m, "%*sdev: %s, id \"%s\"\n", depth * 2, "", driver, id);
}

static void qtree_gb(Mon *m)
{
    int cgb = gb_cgb_hw;
    mon_printf(m, "bus: %s.0\n  type %s\n", cgb ? "gbc-system" : "dmg-system", cgb ? "gbc-system" : "dmg-system");
    qtree_dev(m, 1, "sharp-lr35902", "cpu0");
    mon_printf(m, "    clock-hz = %d\n    state = %s\n    opcodes = 245 + 256 CB-prefixed (11 illegal opcodes lock the CPU)\n",
               (cgb && (G.key1 & 0x80)) ? 8388608 : 4194304, G.locked ? "locked" : G.stopped ? "stop" : G.halted ? "halt" : "running");
    if (cgb) mon_printf(m, "    speed = %s\n    mode = %s\n", (G.key1 & 0x80) ? "double" : "normal", G.cgb_mode ? "color" : "dmg-compatibility");
    qtree_dev(m, 1, cgb ? "gbc-ppu" : "dmg-ppu", "ppu");
    mon_printf(m, "    resolution = 160x144\n    lcd = %s\n    vram = %d x 8 KiB\n    oam = 160 bytes (40 sprites)\n",
               (G.lcdc & 0x80) ? "on" : "off", cgb ? 2 : 1);
    qtree_dev(m, 1, "gb-apu", "apu");
    mon_printf(m, "    channels = pulse1 pulse2 wave noise\n    power = %s\n", G.apu_on ? "on" : "off");
    qtree_dev(m, 1, "gb-timer", "timer");
    mon_printf(m, "    div/tima/tma/tac = yes\n");
    qtree_dev(m, 1, "gb-oam-dma", "dma0");
    if (cgb) {
        qtree_dev(m, 1, "gbc-hdma", "hdma0");
        mon_printf(m, "    active = %s\n", G.hdma_on ? "yes" : "no");
    }
    qtree_dev(m, 1, "gb-ram", "wram");
    mon_printf(m, "    size = %d KiB%s\n", cgb ? 32 : 8, cgb ? " (8 banks of 4 KiB)" : "");
    qtree_dev(m, 1, "gb-ram", "hram");
    mon_printf(m, "    size = 127 bytes\n");
    qtree_dev(m, 1, "gb-boot-rom", "bootrom");
    mon_printf(m, "    file = \"%s\"\n    size = %d bytes\n    crc32 = %08x\n    mapped = %s\n", gb_bios_path, gb_bios_size, gb_bios_crc,
               G.boot_on ? "yes" : "no");
    mon_printf(m, "bus: gb-cart-slot.0\n  type gb-cart-slot\n");
    qtree_dev(m, 1, "gb-cartridge", "cart0");
    mon_printf(m, "    mapper = %s%s\n    rom = %zu KiB\n    ram = %zu bytes\n    battery = %s\n    file = \"%s\"\n", gb_mapper_name(),
               gb_has_rtc ? "+RTC" : "", gb_rom_size / 1024, gb_cram_size, hdr_battery ? "yes" : "no", rom_path);
    mon_printf(m, "bus: gb-joypad.0\n  type gb-joypad\n");
    qtree_dev(m, 1, "gb-joypad", "joypad1");
    mon_printf(m, "    buttons = right left up down a b select start\n");
}

static void qtree_gba(Mon *m)
{
    mon_printf(m, "bus: gba-system.0\n  type gba-system\n");
    qtree_dev(m, 1, "arm7tdmi", "cpu0");
    mon_printf(m, "    clock-hz = 16777216\n    state = %s %s\n    mode = %02X\n    instruction-sets = ARM (32-bit) Thumb (16-bit)\n",
               (GA.cpsr & GA_T) ? "thumb" : "arm", GA.stopped ? "stop" : GA.halted ? "halt" : "running", GA.cpsr & 0x1F);
    qtree_dev(m, 1, "gba-ppu", "ppu");
    mon_printf(m, "    resolution = 240x160\n    video-mode = %d\n    palette = 1 KiB\n    vram = 96 KiB\n    oam = 1 KiB (128 sprites)\n", IO16(0) & 7);
    qtree_dev(m, 1, "gba-apu", "apu");
    mon_printf(m, "    channels = pulse1 pulse2 wave noise direct-sound-a direct-sound-b\n");
    for (int i = 0; i < 4; i++) {
        char id[16]; snprintf(id, sizeof id, "dma%d", i);
        qtree_dev(m, 1, "gba-dma", id);
        mon_printf(m, "    active = %s\n", GA.dma[i].on ? "yes" : "no");
    }
    for (int i = 0; i < 4; i++) {
        char id[16]; snprintf(id, sizeof id, "timer%d", i);
        qtree_dev(m, 1, "gba-timer", id);
    }
    qtree_dev(m, 1, "gba-interrupt-controller", "irq");
    mon_printf(m, "    ime = %d\n    ie = %04X\n    if = %04X\n", GA.ime, GA.ie, GA.iflag);
    qtree_dev(m, 1, "gba-ram", "ewram");
    mon_printf(m, "    size = 256 KiB\n");
    qtree_dev(m, 1, "gba-ram", "iwram");
    mon_printf(m, "    size = 32 KiB\n");
    qtree_dev(m, 1, "gba-boot-rom", "bios");
    mon_printf(m, "    file = \"%s\"\n    size = 16384 bytes\n    crc32 = %08x\n", ga_bios_path, ga_bios_crc);
    mon_printf(m, "bus: gba-cart-slot.0\n  type gba-cart-slot\n");
    qtree_dev(m, 1, "gba-cartridge", "cart0");
    mon_printf(m, "    rom = %zu KiB\n    save = %s\n    file = \"%s\"\n", ga_rom_size / 1024, ga_save_names[ga_save_type], rom_path);
    mon_printf(m, "bus: gba-keypad.0\n  type gba-keypad\n");
    qtree_dev(m, 1, "gba-keypad", "keypad1");
    mon_printf(m, "    buttons = right left up down a b l r select start\n");
}

static void cmd_info(Mon *m, int argc, char **argv)
{
    if (argc < 2) { mon_printf(m, "info: missing subcommand (try 'help')\n"); return; }
    const char *w = argv[1];
    char b1[96], b2[96];
    if (!strcmp(w, "status")) {
        mon_printf(m, "VM status: %s\n", running ? "running" : "paused");
    } else if (machine == MACH_GBA && (!strcmp(w, "registers") || !strcmp(w, "cpus") || !strcmp(w, "cpu"))) {
        for (int i = 0; i < 16; i += 4)
            mon_printf(m, "r%-2d=%08X r%-2d=%08X r%-2d=%08X r%-2d=%08X\n", i, GA.r[i], i + 1, GA.r[i + 1], i + 2, GA.r[i + 2], i + 3, GA.r[i + 3]);
        mon_printf(m, "CPSR=%08X [%c%c%c%c %s mode=%02X%s%s]  next=%08X\n", GA.cpsr, (GA.cpsr & GA_N) ? 'N' : '-', (GA.cpsr & GA_Z) ? 'Z' : '-',
                   (GA.cpsr & GA_C) ? 'C' : '-', (GA.cpsr & GA_V) ? 'V' : '-', (GA.cpsr & GA_T) ? "THUMB" : "ARM", GA.cpsr & 0x1F,
                   (GA.cpsr & GA_I) ? " I" : "", (GA.cpsr & GA_F) ? " F" : "", GA.r[15]);
        mon_printf(m, "IE=%04X IF=%04X IME=%d%s  cycles=%llu frame=%llu\n", GA.ie, GA.iflag, GA.ime, GA.stopped ? " STOP" : GA.halted ? " HALT" : "",
                   (unsigned long long)GA.cycles, (unsigned long long)GA.frame);
    } else if (machine == MACH_GBA && !strcmp(w, "ppu")) {
        mon_printf(m, "DISPCNT=%04X DISPSTAT=%04X VCOUNT=%d BG0CNT=%04X BG1CNT=%04X BG2CNT=%04X BG3CNT=%04X\n", IO16(0), IO16(4), GA.vcount, IO16(8),
                   IO16(10), IO16(12), IO16(14));
        mon_printf(m, "mode %d  frame=%llu\n", IO16(0) & 7, (unsigned long long)GA.frame);
    } else if (machine == MACH_GBA && !strcmp(w, "cart")) {
        char title[13];
        memcpy(title, ga_rom + 0xA0, 12); title[12] = 0;
        for (int i = 0; i < 12; i++) if (title[i] && (title[i] < 32 || title[i] > 126)) title[i] = '?';
        mon_printf(m, "file: %s\ntitle: %s  code: %.4s  maker: %.2s  version: %d\nROM: %zu KiB  save: %s  crc32: %08x\n", rom_path, title, ga_rom + 0xAC, ga_rom + 0xB0,
                   ga_rom[0xBC], ga_rom_size / 1024, ga_save_names[ga_save_type], rom_crc);
    } else if (machine == MACH_GBA && !strcmp(w, "bios")) {
        mon_printf(m, "bios: %s\nsize: 16384 bytes  crc32: %08x\n", ga_bios_path, ga_bios_crc);
    } else if (machine == MACH_GB && (!strcmp(w, "registers") || !strcmp(w, "cpus") || !strcmp(w, "cpu"))) {
        mon_printf(m, "PC=%04X SP=%04X AF=%02X%02X BC=%02X%02X DE=%02X%02X HL=%02X%02X [%c%c%c%c] IME=%d%s\n", G.pc, G.sp,
                   G.r[7], G.f & 0xF0, G.r[0], G.r[1], G.r[2], G.r[3], G.r[4], G.r[5], (G.f & GBF_Z) ? 'Z' : '-',
                   (G.f & GBF_N) ? 'N' : '-', (G.f & GBF_H) ? 'H' : '-', (G.f & GBF_C) ? 'C' : '-', G.ime,
                   G.locked ? " LOCKED (illegal opcode)" : G.stopped ? " STOP" : G.halted ? " HALT" : "");
        mon_printf(m, "IE=%02X IF=%02X DIV=%02X TIMA=%02X TMA=%02X TAC=%02X boot_rom=%s\n", G.ie, G.iflag, G.div >> 8, G.tima,
                   G.tma, G.tac, G.boot_on ? "mapped" : "off");
        mon_printf(m, "cycles=%llu frame=%llu\n", (unsigned long long)G.cycles, (unsigned long long)G.frame);
    } else if (machine == MACH_GB && !strcmp(w, "ppu")) {
        mon_printf(m, "LCDC=%02X STAT=%02X SCY=%02X SCX=%02X LY=%02X LYC=%02X WY=%02X WX=%02X\n", G.lcdc, G.stat, G.scy, G.scx,
                   G.ly, G.lyc, G.wy, G.wx);
        mon_printf(m, "BGP=%02X OBP0=%02X OBP1=%02X LCD=%s mode=%d dot=%d frame=%llu\n", G.bgp, G.obp0, G.obp1,
                   (G.lcdc & 0x80) ? "on" : "off", G.stat & 3, G.dot, (unsigned long long)G.frame);
    } else if (machine == MACH_GB && !strcmp(w, "cart")) {
        char title[17];
        memcpy(title, gb_rom + 0x134, 16);
        title[16] = 0;
        for (int i = 0; i < 16; i++) if (title[i] && (title[i] < 32 || title[i] > 126)) title[i] = '?';
        mon_printf(m, "file: %s\ntitle: %s\ntype: 0x%02X  mapper: %s%s  ROM: %zu KiB  RAM: %zu bytes  battery: %s\n", rom_path,
                   title, gb_cart_type, gb_mapper_name(), gb_has_rtc ? "+RTC" : "", gb_rom_size / 1024, gb_cram_size,
                   hdr_battery ? "yes" : "no");
        mon_printf(m, "nintendo logo: %s  header checksum: %s  CGB flag: %02X  crc32: %08x\n", gb_logo_ok ? "ok" : "BAD",
                   gb_hdr_sum_ok ? "ok" : "BAD", gb_rom[0x143], rom_crc);
    } else if (!strcmp(w, "mappers")) {
        mon_printf(m, "NES cartridge mappers (%zu supported%s):\n", sizeof mapper_list / sizeof *mapper_list,
                   machine == MACH_NES ? ", * = fitted" : "");
        for (size_t i = 0; i < sizeof mapper_list / sizeof *mapper_list; i++)
            mon_printf(m, "%c %3d  %-22s %s\n", machine == MACH_NES && mapper_list[i].id == mapper_id ? '*' : ' ', mapper_list[i].id,
                       mapper_list[i].name, mapper_list[i].boards);
    } else if (machine == MACH_GB && !strcmp(w, "bios")) {
        mon_printf(m, "bios: %s\nsize: %d bytes  crc32: %08x\nrevision: %s\nmapped over %s: %s\n", gb_bios_path, gb_bios_size, gb_bios_crc,
                   gb_bios_name(gb_bios_crc), gb_cgb_hw ? "$0000-$00FF and $0200-$08FF" : "$0000-$00FF",
                   G.boot_on ? "yes (boot ROM still running)" : "no (unmapped via $FF50)");
        if (gb_cgb_hw) mon_printf(m, "mode: %s  speed: %s  VRAM bank: %d  WRAM bank: %d\n", G.cgb_mode ? "Game Boy Color" : "DMG compatibility",
                                  (G.key1 & 0x80) ? "double (8.39 MHz)" : "normal (4.19 MHz)", G.vbk & 1, (G.svbk & 7) ? G.svbk & 7 : 1);
    } else if (!strcmp(w, "registers") || !strcmp(w, "cpus") || !strcmp(w, "cpu")) {
        char fl[9];
        const char *names = "nv-bdizc";
        for (int i = 0; i < 8; i++) fl[i] = (S.p & (0x80 >> i)) ? (char)toupper(names[i]) : names[i];
        fl[8] = 0;
        mon_printf(m, "PC=%04X A=%02X X=%02X Y=%02X SP=%02X P=%02X [%s]\n", S.pc, S.a, S.x, S.y, S.sp, S.p, fl);
        mon_printf(m, "cycles=%llu frame=%llu nmi_pending=%d\n", (unsigned long long)S.cycles,
                   (unsigned long long)S.frame, S.need_nmi);
    } else if (!strcmp(w, "ppu")) {
        mon_printf(m, "CTRL=%02X MASK=%02X STATUS=%02X OAMADDR=%02X v=%04X t=%04X x=%d w=%d\n", S.ctrl, S.mask,
                   S.status, S.oam_addr, S.v, S.t, S.fx, S.w);
        mon_printf(m, "scanline=%d dot=%d frame=%llu\n", S.scan, S.dot, (unsigned long long)S.frame);
    } else if (!strcmp(w, "cart")) {
        mon_printf(m, "file: %s\nmapper: %d (%s)  PRG: %zu KiB  CHR: %zu KiB %s  battery: %s\ncrc32: %08x\n", rom_path,
                   mapper_id, mapper_find(mapper_id)->name, prg_size / 1024, chr_is_ram ? (size_t)8 : chr_size / 1024, chr_is_ram ? "(RAM)" : "(ROM)",
                   hdr_battery ? "yes" : "no", rom_crc);
        mon_printf(m, "mirroring: %s\nregion: %s\n", mirror_name(),
                   nes_pal ? "PAL (RP2A07/RP2C07, 1.66 MHz, 312 lines, 50.007 Hz)" : "NTSC (RP2A03/RP2C02, 1.79 MHz, 262 lines, 60.099 Hz)");
    } else if (!strcmp(w, "joypad")) {
        for (int i = 0; i < (machine == MACH_NES ? 2 : 1); i++) {
            if (zapper[i].present) mon_printf(m, "port%d: %s '%s' (replaces the joypad)\n", i + 1, ZAPPER_DRIVER, zapper[i].id);
            else mon_printf(m, "joypad%d: vnc=%s monitor=%s\n", i + 1, btn_str(pad_host[i], b1, sizeof b1),
                            btn_str(pad_mon[i], b2, sizeof b2));
        }
    } else if (!strcmp(w, "zapper") && machine != MACH_NES) {
        mon_printf(m, "The NES Zapper light gun is only available on the NES machine\n");
    } else if (!strcmp(w, "zapper")) {
        int cnt = 0;
        for (int i = 0; i < 2; i++) {
            const Zapper *z = &zapper[i];
            if (!z->present) continue;
            cnt++;
            mon_printf(m, "%s: port=%d aim=%s trigger=%s light=%s\n", z->id, z->port, zapper_aim_str(z, b1, sizeof b1),
                       zapper_trigger(z) ? "pulled" : "released", zapper_light(z) ? "yes" : "no");
        }
        if (!cnt) mon_printf(m, "No %s attached (use -device %s or device_add)\n", ZAPPER_DRIVER, ZAPPER_DRIVER);
    } else if (!strcmp(w, "qtree") && machine == MACH_GB) {
        qtree_gb(m);
    } else if (!strcmp(w, "qtree") && machine == MACH_GBA) {
        qtree_gba(m);
    } else if (!strcmp(w, "qtree")) {
        mon_printf(m, "bus: nes-ports.0\n  type nes-ports\n");
        for (int i = 0; i < 2; i++) {
            const Zapper *z = &zapper[i];
            if (!z->present) {
                mon_printf(m, "  dev: nes-joypad, id \"joypad%d\"\n    port = %d\n", i + 1, i + 1);
                continue;
            }
            mon_printf(m, "  dev: %s, id \"%s\"\n    port = %d\n    radius = %d\n    threshold = %d\n"
                          "    persistence = %d\n    release-ms = %d\n    aim = %s\n",
                       ZAPPER_DRIVER, z->id, z->port, z->radius, z->threshold, z->persistence, z->release_ms,
                       zapper_aim_str(z, b1, sizeof b1));
        }
        for (int n = 0; mapper_desk && n < ND_N; n++) if (nd_id[n][0]) qtree_dev(m, 1, nd_driver[n], nd_id[n]);
    } else if (!strcmp(w, "keys")) {
        for (int p = 0; p < 2; p++)
            for (int i = 0; i < NBTN; i++) {
                char keys[160] = "";
                for (int k = 0; k < nbinds; k++)
                    if (binds[k].player == p && binds[k].mask == btn_names[i].m) {
                        if (keys[0]) strncat(keys, " ", sizeof keys - strlen(keys) - 1);
                        strncat(keys, keyname_of(binds[k].ks), sizeof keys - strlen(keys) - 1);
                    }
                mon_printf(m, "p%d.%-6s %s\n", p + 1, btn_names[i].n, keys);
            }
        mon_printf(m, "hotkeys: F5 quick-save, F7 quick-load, F8/Pause pause\n");
    } else if (!strcmp(w, "snapshots")) {
        SnapInfo *a;
        int n = snap_list(&a);
        if (!n) mon_printf(m, "There is no snapshot available.\n");
        else {
            mon_printf(m, "List of snapshots present on all disks:\n");
            mon_printf(m, "%-9s %-24s %10s %19s   %s\n", "ID", "TAG", "VM SIZE", "DATE", "VM CLOCK");
            for (int i = 0; i < n; i++) {
                char dt[32], clk[32], sz[24];
                time_t t = (time_t)a[i].h.created;
                struct tm tmv;
                localtime_r(&t, &tmv);
                strftime(dt, sizeof dt, "%Y-%m-%d %H:%M:%S", &tmv);
                fmt_clock(a[i].h.frame, clk, sizeof clk);
                snprintf(sz, sizeof sz, "%ld KiB", (a[i].fsize + 1023) / 1024);
                mon_printf(m, "%-9u %-24s %10s %s   %s\n", a[i].h.id, a[i].h.tag, sz, dt, clk);
            }
        }
        free(a);
    } else if (!strcmp(w, "vnc")) {
        if (vnc_fd < 0) { mon_printf(m, "Server: disabled\n"); return; }
        mon_printf(m, "Server:\n     address: %s\n        auth: none\n", vnc_addr);
        int cnt = 0;
        for (int i = 0; i < MAX_VC; i++)
            if (vcs[i] && vcs[i]->state == 3) {
                mon_printf(m, "Client:\n     address: %s\n      format: %dbpp\n", vcs[i]->peer, vcs[i]->bpp);
                cnt++;
            }
        if (!cnt) mon_printf(m, "Client: none\n");
    } else if (machine == MACH_GB && !strcmp(w, "block")) {
        mon_printf(m, "gb0 (cartridge): %s (gb, read-only)\n    Attached to:      /machine/cart\n", rom_path);
        mon_printf(m, "bios0 (boot ROM): %s (256 bytes, read-only)\n    Attached to:      /machine/bootrom\n", gb_bios_path);
        mon_printf(m, "    Snapshots in:     %s%s\n", snapdir, snap_is_tmp ? " (temporary, -snapshot)" : "");
    } else if (!strcmp(w, "block")) {
        mon_printf(m, "nes0 (cartridge): %s (nes, read-only)\n    Attached to:      /machine/cart\n", rom_path);
        mon_printf(m, "    Snapshots in:     %s%s\n", snapdir, snap_is_tmp ? " (temporary, -snapshot)" : "");
    } else if (!strcmp(w, "sram")) {
        if (!sram_enabled) mon_printf(m, "sram: disabled (cartridge has no battery; use -sram file to force)\n");
        else mon_printf(m, "sram: %s  (%zu bytes = %zu KiB, %llu writes this session)\n", sram_path, sram_size, sram_size / 1024, (unsigned long long)sram_writes);
    } else if (!strcmp(w, "audio")) {
        if (!audio_dev) { mon_printf(m, "audio: disabled (needs -audiodev plus -machine nes-ntsc,audiodev=<id>)\n"); return; }
        mon_printf(m, "audiodev: %s (%s%s%s)  %u Hz mono s16le\n", audio_dev->id,
                   audio_dev->kind == AK_PA ? "pa" : "wav", audio_dev->kind == AK_PA && audio_dev->server[0] ? ", server=" : "",
                   audio_dev->kind == AK_PA ? audio_dev->server : "", audio_rate);
        mon_printf(m, "samples produced: %llu  dropped: %llu%s\n", (unsigned long long)audio_samples,
                   (unsigned long long)audio_dropped, audio_dead ? "  (backend failed)" : "");
    } else if (!strcmp(w, "name")) {
        mon_printf(m, "%s\n", g_name);
    } else if (!strcmp(w, "version")) {
        mon_printf(m, "%s (VNES)\n", VNES_VERSION);
    } else {
        mon_printf(m, "unknown info subcommand '%s'\n", w);
    }
}

static int mon_sendkey(Mon *m, char *spec, double ms)
{
    int pl[8], n = 0;
    uint8_t mk[8];
    char *save = NULL;
    for (char *tok = strtok_r(spec, "-", &save); tok; tok = strtok_r(NULL, "-", &save)) {
        if (n >= 8) { mon_printf(m, "too many keys\n"); return -1; }
        int player = 0;
        const char *t = tok;
        if (!strncasecmp(t, "p1.", 3)) t += 3;
        else if (!strncasecmp(t, "p2.", 3)) { player = 1; t += 3; }
        uint8_t mask = 0;
        for (int i = 0; i < NBTN; i++) if (!strcasecmp(t, btn_names[i].n)) mask = btn_names[i].m;
        if (!mask) {
            uint32_t ks;
            if (!parse_keyname(t, &ks))
                for (int i = 0; i < nbinds; i++)
                    if (binds[i].ks == ks) { mask = binds[i].mask; player = binds[i].player; break; }
        }
        if (!mask) { mon_printf(m, "unknown key '%s'\n", tok); return -1; }
        pl[n] = player; mk[n] = mask; n++;
    }
    if (!n) { mon_printf(m, "sendkey: no keys given\n"); return -1; }
    uint64_t frames = (uint64_t)(ms * g_fps / 1000.0 + 0.999);
    if (frames < 1) frames = 1;
    for (int i = 0; i < n; i++)
        if (hold_add(pl[i], mk[i], frames)) { mon_printf(m, "too many held keys\n"); return -1; }
    return 0;
}

static uint8_t ga_peek8(uint32_t a)
{
    switch (a >> 24) {
    case 0: return a < 0x4000 ? ga_bios[a] : 0;
    case 2: return GA.ewram[a & 0x3FFFF];
    case 3: return GA.iwram[a & 0x7FFF];
    case 4: return (a & 0xFFFFFF) < 0x400 ? (uint8_t)(ga_io_rd16(a & 0x3FE) >> ((a & 1) * 8)) : 0;
    case 5: return GA.pal[a & 0x3FF];
    case 6: return GA.vram[ga_vram_off(a)];
    case 7: return GA.oam[a & 0x3FF];
    case 8: case 9: case 10: case 11: case 12: case 13: { uint32_t o = a & 0x1FFFFFF; return o < ga_rom_size ? ga_rom[o] : 0; }
    case 14: case 15: return GA.save[a & 0x1FFFF];
    default: return 0;
    }
}

static uint8_t mem_peek(uint32_t a, int ppu)
{
    if (machine == MACH_GBA) return ga_peek8(a);
    a &= 0xFFFF;
    if (machine == MACH_GB) return ppu ? G.vram[a & 0x1FFF] : gb_rd_raw(a);   /* xp = VRAM on the Game Boy */
    return ppu ? ppu_read(a) : bus_peek(a);
}

static void cmd_examine(Mon *m, const char *fmt, int argc, char **argv, int ppu)
{
    int count = 1, size = 1;
    char f = 'x';
    if (fmt && *fmt) {
        const char *p = fmt;
        if (isdigit((unsigned char)*p)) { count = atoi(p); while (isdigit((unsigned char)*p)) p++; }
        for (; *p; p++) {
            if (*p == 'b') size = 1;
            else if (*p == 'h') size = 2;
            else if (*p == 'w') size = 4;
            else if (strchr("xduc", *p)) f = *p;
            else { mon_printf(m, "invalid format '%c' (use x d u c and b h w)\n", *p); return; }
        }
    }
    unsigned long addr;
    if (argc < 2 || parse_num(argv[1], &addr)) { mon_printf(m, "usage: %s /Nfs <addr>\n", ppu ? "xp" : "x"); return; }
    if (count < 1) count = 1;
    if (count > 4096) count = 4096;
    int per = size == 4 ? 4 : 8;
    for (int i = 0; i < count; i++) {
        if (i % per == 0) mon_printf(m, "%s%04lx:", i ? "\n" : "", (addr + (unsigned long)(i * size)) & (machine == MACH_GBA ? 0xFFFFFFFFul : ppu ? 0x3FFF : 0xFFFF));
        uint32_t v = 0;
        for (int k = 0; k < size; k++) {
            unsigned long a = (addr + (unsigned long)(i * size + k)) & (machine == MACH_GBA ? 0xFFFFFFFFul : ppu ? 0x3FFF : 0xFFFF);
            uint32_t byte = mem_peek((uint32_t)a, ppu);
            v |= byte << (8 * k);
        }
        switch (f) {
        case 'x': mon_printf(m, " 0x%0*x", size * 2, v); break;
        case 'd': mon_printf(m, " %d", size == 1 ? (int)(int8_t)v : size == 2 ? (int)(int16_t)v : (int)v); break;
        case 'u': mon_printf(m, " %u", v); break;
        default: mon_printf(m, " '%c'", (v >= 32 && v < 127) ? (int)v : '.'); break;
        }
    }
    mon_printf(m, "\n");
}

static void cmd_memsave(Mon *m, int argc, char **argv, int ppu)
{
    unsigned long addr, len;
    if (argc < 4 || parse_num(argv[1], &addr) || parse_num(argv[2], &len)) {
        mon_printf(m, "usage: %s <addr> <len> <file>\n", argv[0]);
        return;
    }
    FILE *f = fopen(argv[3], "wb");
    if (!f) { mon_printf(m, "cannot open '%s': %s\n", argv[3], strerror(errno)); return; }
    for (unsigned long i = 0; i < len; i++) {
        unsigned long a = (addr + i) & (machine == MACH_GBA ? 0xFFFFFFFFul : ppu ? 0x3FFF : 0xFFFF);
        fputc(mem_peek((uint32_t)a, ppu), f);
    }
    fclose(f);
}

static void exec_cmd(Mon *m, char *line)
{
    char *p = line;
    while (isspace((unsigned char)*p)) p++;
    if (!*p) return;
    /* command word, optionally with /fmt attached (x/20xb) */
    char *argv[16];
    int argc = 0;
    char *fmt = NULL;
    char *w = p;
    while (*p && !isspace((unsigned char)*p) && *p != '/') p++;
    char saved = *p;
    *p = 0;
    argv[argc++] = w;
    if (saved == '/') {
        fmt = ++p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = 0;
    } else if (saved) p++;
    while (*p && argc < 16) {
        while (isspace((unsigned char)*p)) p++;
        if (!*p) break;
        if (*p == '/' && !fmt && (!strcmp(argv[0], "x") || !strcmp(argv[0], "xp"))) {
            fmt = ++p;
            while (*p && !isspace((unsigned char)*p)) p++;
            if (*p) *p++ = 0;
            continue;
        }
        argv[argc++] = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = 0;
    }
    const char *c = argv[0];
    char err[1200];
    if (!strcmp(c, "help") || !strcmp(c, "?")) mon_help(m);
    else if (!strcmp(c, "info")) cmd_info(m, argc, argv);
    else if (!strcmp(c, "stop")) set_running(0);
    else if (!strcmp(c, "midi")) {
        if (!mapper_desk || !nd_id[ND_MIDI][0] || argc < 2) mon_printf(m, "usage (NESPC only): midi <note 0-127> [velocity, 0 = off]\n");
        else adp_note(atoi(argv[1]), argc > 2 ? atoi(argv[2]) & 127 : 100);
    }
    else if (!strcmp(c, "type")) {
        if (!mapper_desk || !nd_id[ND_KBD][0]) mon_printf(m, "Error: no NESPC keyboard on this machine\n");
        else for (int i = 1; i < argc; i++) {
            for (const char *t = argv[i]; *t; t++) adp_key((uint8_t)*t, 1);
            adp_key(i + 1 < argc ? ' ' : 0xff0d, 1);
        }
    }
    else if (!strcmp(c, "cont") || !strcmp(c, "c")) set_running(1);
    else if (!strcmp(c, "quit") || !strcmp(c, "q") || !strcmp(c, "system_powerdown")) g_quit = 1;
    else if (!strcmp(c, "system_reset")) {
        static uint8_t keep[131072];
        if (machine == MACH_GBA) {
            memcpy(keep, GA.save, sizeof GA.save);
            ga_power();
            if (sram_enabled) memcpy(GA.save, keep, sizeof GA.save);
        } else if (machine == MACH_GB) {
            memcpy(keep, G.cram, sizeof G.cram);
            gb_power();
            if (sram_enabled) memcpy(G.cram, keep, sizeof G.cram);          /* battery RAM survives a reset */
        } else {
            memcpy(keep, S.prg_ram, nes_ram_size);
            console_power();
            if (sram_enabled) memcpy(S.prg_ram, keep, nes_ram_size);    /* battery RAM survives a reset */
        }
        holds_clear();
        zapper_reset_state();
    } else if (!strcmp(c, "sramsave")) {
        if (!sram_enabled) mon_printf(m, "no battery RAM file in use (cartridge has no battery; use -sram file)\n");
        else sram_flush();
    }
    else if (!strcmp(c, "step")) {
        long n = argc > 1 ? atol(argv[1]) : 1;
        if (n < 1) n = 1;
        if (n > 1000000) n = 1000000;
        while (n--) run_one_frame();
    } else if (!strcmp(c, "speed")) {
        if (argc < 2) { mon_printf(m, "speed: %s\n", speed == 0 ? "max" : "see value"); if (speed) mon_printf(m, "%.3g\n", speed); }
        else if (!strcmp(argv[1], "max")) { speed = 0; next_frame_ns = now_ns(); }
        else {
            double v = atof(argv[1]);
            if (v <= 0 || v > 100) mon_printf(m, "speed must be between 0.01 and 100 (or 'max')\n");
            else { speed = v; next_frame_ns = now_ns(); }
        }
    } else if (!strcmp(c, "savevm")) {
        if (do_savevm(argc > 1 ? argv[1] : NULL, err, sizeof err)) mon_printf(m, "Error: %s\n", err);
    } else if (!strcmp(c, "loadvm")) {
        if (argc < 2) mon_printf(m, "usage: loadvm <tag|id>\n");
        else if (do_loadvm(argv[1], err, sizeof err)) mon_printf(m, "Error: %s\n", err);
    } else if (!strcmp(c, "delvm")) {
        if (argc < 2) mon_printf(m, "usage: delvm <tag|id>\n");
        else if (do_delvm(argv[1], err, sizeof err)) mon_printf(m, "Error: %s\n", err);
    } else if (!strcmp(c, "device_add")) {
        if (argc < 2) mon_printf(m, "usage: device_add <driver>[,prop=val...]  (device_add help lists drivers)\n");
        else if (!strcmp(argv[1], "help") || !strcmp(argv[1], "?")) mon_printf(m, "%s", DEVICE_LIST_HELP);
        else {
            char spec[512] = "";
            for (int i = 1; i < argc; i++) strncat(spec, argv[i], sizeof spec - strlen(spec) - 1);
            int r = device_add(spec, err, sizeof err);
            if (r < 0) mon_printf(m, "Error: %s\n", err);
            else if (r > 0) mon_printf(m, "%s", DEVICE_PROPS_HELP);
        }
    } else if (!strcmp(c, "device_del")) {
        if (argc < 2) mon_printf(m, "usage: device_del <id>\n");
        else if (device_del(argv[1], err, sizeof err)) mon_printf(m, "Error: %s\n", err);
    } else if (!strcmp(c, "zapper_aim") || !strcmp(c, "zapper_fire")) {
        int aim = !strcmp(c, "zapper_aim"), ai = 1;
        Zapper *z = argc > 1 ? zapper_find(argv[1]) : NULL;
        if (z) ai = 2;
        else z = zapper[1].present ? &zapper[1] : zapper[0].present ? &zapper[0] : NULL;
        if (!z) mon_printf(m, "No %s attached (use -device %s or device_add)\n", ZAPPER_DRIVER, ZAPPER_DRIVER);
        else if (aim) {
            unsigned long x, y;
            if (argc == ai + 1 && !strcmp(argv[ai], "off")) z->x = z->y = -1;
            else if (argc != ai + 2 || parse_num(argv[ai], &x) || parse_num(argv[ai + 1], &y) || x >= FBW || y >= FBH)
                mon_printf(m, "usage: zapper_aim [id] <x 0..%d> <y 0..%d> | off\n", FBW - 1, FBH - 1);
            else { z->x = (int)x; z->y = (int)y; }
        } else {
            double ms = argc > ai ? atof(argv[ai]) : 100.0;
            uint64_t frames = (uint64_t)(ms * g_fps / 1000.0 + 0.999);
            if (frames < 1) frames = 1;
            z->mon_until = S.frame + frames;
        }
    } else if (!strcmp(c, "sendkey")) {
        if (argc < 2) mon_printf(m, "usage: sendkey <key[-key...]> [hold-ms]\n");
        else mon_sendkey(m, argv[1], argc > 2 ? atof(argv[2]) : 100.0);
    } else if (!strcmp(c, "screendump")) {
        if (argc < 2) mon_printf(m, "usage: screendump <file>\n");
        else if (write_screenshot(argv[1])) mon_printf(m, "cannot write '%s': %s\n", argv[1], strerror(errno));
    } else if (!strcmp(c, "x")) cmd_examine(m, fmt, argc, argv, 0);
    else if (!strcmp(c, "xp")) cmd_examine(m, fmt, argc, argv, 1);
    else if (!strcmp(c, "memsave")) cmd_memsave(m, argc, argv, 0);
    else if (!strcmp(c, "pmemsave")) cmd_memsave(m, argc, argv, 1);
    else if (!strcmp(c, "poke")) {
        unsigned long a, v;
        if (argc < 3 || parse_num(argv[1], &a) || parse_num(argv[2], &v)) mon_printf(m, "usage: poke <addr> <value>\n");
        else if (machine == MACH_GBA) ga_wr8((uint32_t)a, (uint8_t)v);
        else if (machine == MACH_GB) gb_wr_raw((uint16_t)a, (uint8_t)v);
        else bus_wr((uint16_t)a, (uint8_t)v);
    } else mon_printf(m, "unknown command: '%s'\n", c);
}

static void mon_prompt(Mon *m) { mon_printf(m, "(vnes) "); }

static void mon_input(Mon *m)
{
    char buf[512];
    ssize_t n = read(m->fd, buf, sizeof buf);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        mon_close(m);
        return;
    }
    for (ssize_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)buf[i];
        if (m->iac) { m->iac--; continue; }
        if (ch == 255) { m->iac = 2; continue; }
        if (ch == '\r') continue;
        if (ch == 4) { mon_close(m); return; }
        if (ch == 8 || ch == 127) { if (m->len) m->len--; continue; }
        if (ch == '\n') {
            m->line[m->len] = 0;
            m->len = 0;
            exec_cmd(m, m->line);
            if (g_quit) return;
            mon_prompt(m);
            continue;
        }
        if (m->len < (int)sizeof m->line - 1) m->line[m->len++] = (char)ch;
    }
}

static Mon *mon_add(int fd, int ofd, int stdio_mode)
{
    for (int i = 0; i < MAX_MON; i++)
        if (!mons[i]) {
            Mon *m = calloc(1, sizeof *m);
            m->fd = fd; m->ofd = ofd; m->stdio = stdio_mode;
            mons[i] = m;
            return m;
        }
    return NULL;
}

static void mon_banner(Mon *m)
{
    mon_printf(m, "VNES %s monitor - type 'help' for more information\n", VNES_VERSION);
    mon_prompt(m);
}

static void mon_accept(MonListen *l)
{
    int fd = accept(l->fd, NULL, NULL);
    if (fd < 0) return;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    Mon *m = mon_add(fd, fd, 0);
    if (!m) { close(fd); return; }
    mon_banner(m);
}

static void mon_setup(const char *spec)
{
    if (!strcmp(spec, "stdio")) {
        Mon *m = mon_add(0, 1, 1);
        if (m) mon_banner(m);
    } else if (!strcmp(spec, "none") || !strcmp(spec, "null") || !strcmp(spec, "vc")) {
        /* no monitor */
    } else if (!strncmp(spec, "tcp:", 4) || !strncmp(spec, "telnet:", 7)) {
        const char *hp = strchr(spec, ':') + 1;
        char buf[200];
        snprintf(buf, sizeof buf, "%.*s", (int)strcspn(hp, ","), hp);
        char *colon = strrchr(buf, ':');
        if (!colon) die("-monitor: expected tcp:[host]:port, got '%s'", spec);
        *colon = 0;
        const char *host = *buf ? buf : "127.0.0.1";
        if (!strcmp(host, "localhost")) host = "127.0.0.1";
        int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)atoi(colon + 1));
        if (!inet_aton(host, &sa.sin_addr)) die("-monitor: bad host '%s'", host);
        if (bind(fd, (struct sockaddr *)&sa, sizeof sa) || listen(fd, 4))
            die("-monitor: cannot listen on %s:%s: %s", host, colon + 1, strerror(errno));
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        mlis[nmlis].fd = fd; mlis[nmlis].path[0] = 0; nmlis++;
    } else if (!strncmp(spec, "unix:", 5)) {
        const char *path = spec + 5;
        char pb[104];
        snprintf(pb, sizeof pb, "%.*s", (int)strcspn(path, ","), path);
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof sa);
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof sa.sun_path, "%s", pb);
        unlink(pb);
        if (bind(fd, (struct sockaddr *)&sa, sizeof sa) || listen(fd, 4))
            die("-monitor: cannot listen on '%s': %s", pb, strerror(errno));
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        mlis[nmlis].fd = fd; snprintf(mlis[nmlis].path, sizeof mlis[nmlis].path, "%s", pb); nmlis++;
    } else {
        die("-monitor: unsupported backend '%s' (use stdio, tcp:host:port,server,nowait, unix:path,server,nowait or none)", spec);
    }
}

/* ------------------------------------------------------------------ */
/* Command line (QEMU style)                                            */
/* ------------------------------------------------------------------ */
/* Apply NTSC or PAL timing: scanlines per frame, CPU clock, APU rate tables and frame counter steps, frame pacing. */
static void nes_set_region(int pal)
{
    nes_pal = pal;
    nes_lines = pal ? 312 : 262;
    nes_pre = nes_lines - 1;
    g_cpu_hz = pal ? 1662607.0 : 1789773.0;
    g_fps = pal ? 50.0070 : 60.0988;                           /* 33247.5 / 29780.5 CPU cycles per frame */
    g_frame_ns = pal ? 19997209ULL : 16639267ULL;
    noise_tab = pal ? noise_per_pal : noise_per_ntsc;
    dmc_tab = pal ? dmc_per_pal : dmc_per_ntsc;
    if (pal) { fc_s1 = 8313; fc_s2 = 16627; fc_s3 = 24939; fc_s4 = 33253; fc_w4 = 33254; fc_s5 = 41565; fc_w5 = 41566; }
    else { fc_s1 = 7457; fc_s2 = 14913; fc_s3 = 22371; fc_s4 = 29829; fc_w4 = 29830; fc_s5 = 37281; fc_w5 = 37282; }
}

/* does the file name look like a European release? (a hint only: most iNES headers do not carry the region) */
static int name_looks_pal(const char *path)
{
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    static const char *tags[] = {"(E)", "(Europe", "(PAL", "(Germany", "(France", "(Spain", "(Italy", "(Sweden", "(UK", "(Australia",
                                 "[E]", "(Netherlands", "(Scandinavia", "(Denmark", "(Finland", "(Norway"};
    for (size_t i = 0; i < sizeof tags / sizeof *tags; i++)
        if (strstr(b, tags[i])) return 1;
    return 0;
}

/* which machine does this ROM belong to: iNES magic -> NES, Nintendo logo in the header (or .gb/.gbc) -> Game Boy */
static int detect_machine(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return MACH_NES;                       /* the loader reports the error */
    uint8_t h[0x150];
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n >= 4 && !memcmp(h, "NES\x1a", 4)) return MACH_NES;
    if (n >= 0x134 && !memcmp(h + 0x104, gb_logo, 48)) return MACH_GB;
    const char *ext = strrchr(path, '.');
    if (ext && (!strcasecmp(ext, ".gb") || !strcasecmp(ext, ".gbc"))) return MACH_GB;
    if (n >= 0xC0 && h[0xB2] == 0x96 && !memcmp(h + 4, ga_logo_sig, 12)) return MACH_GBA;
    if (ext && !strcasecmp(ext, ".gba")) return MACH_GBA;
    return MACH_NES;
}

static void usage(FILE *f)
{
    fprintf(f,
        "VNES %s - NES and Game Boy emulator controlled over VNC, with a QEMU-style monitor\n"
        "usage: vnes [options] [rom.nes | rom.gb]\n\n"
        "Standard options:\n"
        "-drive file=rom.nes[,format=nes]  select the cartridge (or just pass the file name)\n"
        "-rom rom.nes                      short for -drive file=rom.nes\n"
        "-machine nes-ntsc|nes-pal|dmg|gbc|gba[,audiodev=id]  console model (-machine help lists them); audiodev gives it sound.\n"
        "                                  Without -machine the ROM decides: iNES -> nes-ntsc (nes-pal when the header says PAL),\n"
        "                                  Game Boy -> dmg, Game Boy Color -> gbc, Game Boy Advance -> gba. nes-pal is the 50 Hz RP2A07/RP2C07 console: 312 lines, 1.66 MHz CPU\n"
        "-bios boot.bin                    boot ROM, required for the Game Boy family: 256 bytes = DMG/DMG0, 2304 = Game Boy Color, 16384 = Game Boy Advance\n"
        "-audiodev pa,id=snd0,server=127.0.0.1   sound backend: pa (PulseAudio) | wav,path=f.wav | none\n"
        "                                  options: out.frequency=44100, out.buffer-length=60000 (us)\n"
        "-device zapper-light-gun[,id=zap0][,port=2][,radius=2][,threshold=170][,persistence=26][,release-ms=100]\n"
        "                                  plug an NES Zapper into a controller port (replaces that port's joypad);\n"
        "                                  VNC pointer aims, left button pulls the trigger.  -device help lists devices,\n"
        "                                  -device zapper-light-gun,help describes the options\n"
        "-name name                        name shown by VNC viewers\n"
        "-S                                freeze CPU at startup (use 'cont' in the monitor)\n"
        "-snapshot                         keep snapshots in a temp dir, deleted on exit\n"
        "-loadvm tag                       start from snapshot 'tag'\n"
        "-nographic | -display none        no VNC unless -vnc is given; monitor on stdio\n"
        "-vnc [host]:display               VNC on host:5900+display (default 127.0.0.1:0)\n"
        "-vnc none                         disable VNC\n"
        "-monitor dev                      stdio | tcp:[host]:port,server,nowait |\n"
        "                                  unix:path,server,nowait | none\n"
        "-pidfile file                     write the process id to file\n"
        "-version, -h                      show version / help\n\n"
        "VNES options:\n"
        "-scale N                          VNC scaling 1..6 (default 2)\n"
        "-speed F                          emulation speed factor, or 'max' (default 1)\n"
        "-snapshot-dir dir                 where snapshots are stored (default <rom>.snapshots)\n"
        "-sram file|none                   battery RAM file (default <rom>.sav for battery carts); on the Game Boy it\n"
        "                                  holds the cartridge RAM (8 KiB on typical carts) and forces 8 KiB on RAM-less carts\n"
        "-palette green|gray               Game Boy LCD colours (default green)\n"
        "-keyhold N                        min. frames a key press is held, default 3 (fixes\n"
        "                                  lost taps from touch keyboards such as bVNC)\n"
        "-keymap spec                      e.g. p1.a=x:k:space,p1.b=z:j,p2.start=kp_enter\n\n"
        "Default keys (P1): D-pad arrows/WASD, B=Z/J, A=X/K/Space, Start=Enter/E,\n"
        "Select=Right-Shift/Backspace/Q; F5 quick-save, F7 quick-load, F8/Pause pause.\n",
        VNES_VERSION);
}

static const struct { const char *name, *alias_of, *desc; } machines[] = {
    {"nes-ntsc", NULL, "Nintendo Entertainment System (NTSC): RP2A03G CPU + APU, RP2C02G PPU, 2 joypads (default)"},
    {"nes", "nes-ntsc", NULL},
    {"ntsc", "nes-ntsc", NULL},
    {"nes-pal", NULL, "Nintendo Entertainment System (PAL): RP2A07 CPU + APU (1.66 MHz), RP2C07 PPU (312 lines, 50 Hz), 2 joypads"},
    {"pal", "nes-pal", NULL},
    {"dmg", NULL, "Nintendo Game Boy (DMG-01): Sharp LR35902, 160x144 LCD, 4 channel APU, 8 KiB VRAM + 8 KiB WRAM; needs -bios"},
    {"gb", "dmg", NULL},
    {"gameboy", "dmg", NULL},
    {"gbc", NULL, "Nintendo Game Boy Color (CGB): Sharp LR35902 with double speed, 160x144 colour LCD (8+8 palettes), 2 x 8 KiB VRAM + 32 KiB WRAM, HDMA; needs a 2304-byte -bios"},
    {"cgb", "gbc", NULL},
    {"gameboy-color", "gbc", NULL},
    {"gba", NULL, "Nintendo Game Boy Advance (AGB): ARM7TDMI 16.78 MHz, 240x160 LCD, 96 KiB VRAM, 32+256 KiB RAM, DMA/timers, DirectSound + 4 PSG channels; needs the 16 KiB -bios"},
    {"agb", "gba", NULL},
    {"gameboy-advance", "gba", NULL},
};

static void machine_help(void)
{
    printf("Supported machines are:\n");
    for (size_t i = 0; i < sizeof machines / sizeof *machines; i++) {
        if (machines[i].alias_of) printf("%-12s alias of %s\n", machines[i].name, machines[i].alias_of);
        else printf("%-12s %s\n", machines[i].name, machines[i].desc);
    }
}

static void machine_parse(char *spec)
{
    char *save = NULL;
    for (char *tok = strtok_r(spec, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (!strncmp(tok, "audiodev=", 9)) { snprintf(machine_audiodev, sizeof machine_audiodev, "%s", tok + 9); continue; }
        if (!strncmp(tok, "type=", 5)) tok += 5;
        else if (strchr(tok, '=')) continue; /* other QEMU machine properties: ignored */
        if (!strcmp(tok, "help") || !strcmp(tok, "?")) { machine_help(); exit(0); }
        int ok = 0;
        for (size_t k = 0; k < sizeof machines / sizeof *machines; k++)
            if (!strcmp(tok, machines[k].name)) ok = 1;
        if (!ok) die("unsupported machine type '%s' (use -machine help)", tok);
        machine = (!strcmp(tok, "dmg") || !strcmp(tok, "gb") || !strcmp(tok, "gameboy") || !strcmp(tok, "gbc") || !strcmp(tok, "cgb") ||
                   !strcmp(tok, "gameboy-color")) ? MACH_GB : MACH_NES;
        if (machine == MACH_GB) gb_want = (!strcmp(tok, "gbc") || !strcmp(tok, "cgb") || !strcmp(tok, "gameboy-color")) ? 2 : 1;
        if (!strcmp(tok, "gba") || !strcmp(tok, "agb") || !strcmp(tok, "gameboy-advance")) machine = MACH_GBA;
        machine_set = 1;
        if (machine == MACH_NES) { nes_region_set = 1; nes_pal_opt = !strcmp(tok, "nes-pal") || !strcmp(tok, "pal"); }
    }
}

static void drive_parse(char *spec, char **file)
{
    char *save = NULL, *f = NULL;
    int sd = 0, ro = 0, none = 0;
    char *id = NULL;
    for (char *tok = strtok_r(spec, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (!strncmp(tok, "file=", 5)) f = tok + 5;
        else if (!strcmp(tok, "if=sd")) sd = 1;
        else if (!strcmp(tok, "if=none")) none = 1;
        else if (!strncmp(tok, "id=", 3)) id = tok + 3;
        else if (!strcmp(tok, "readonly=on") || !strcmp(tok, "readonly")) ro = 1;
        else if (!strchr(tok, '=') && !f) f = tok;
    }
    if (!f) die("-drive: file= is missing");
    if (none) {
        if (!id || ndrives == 4) die("-drive if=none needs id=<name> (at most 4 drives)");
        snprintf(drives[ndrives].id, sizeof drives[0].id, "%s", id);
        snprintf(drives[ndrives].file, sizeof drives[0].file, "%s", f);
        drives[ndrives++].ro = ro;
    } else if (sd || !strncmp(f, "fat:", 4)) sd_attach(f, ro);
    else *file = strdup(f);
}

static char *need_arg(int *i, int argc, char **argv, const char *name)
{
    if (*i + 1 >= argc) die("option '-%s' requires an argument", name);
    return argv[++(*i)];
}

static void onsig(int s) { (void)s; g_quit = 1; }

int main(int argc, char **argv)
{
    char *sd_dev = NULL, *rom = NULL, *vnc_spec = NULL, *mon_specs[8], *loadvm_tag = NULL, *snapdir_opt = NULL;
    char *pidfile = NULL, *keymap = NULL, *name_opt = NULL, *sram_opt = NULL, *bios_opt = NULL, *palette_opt = NULL;
    int nmon = 0, display_none = 0, nographic = 0, freeze = 0, snap_tmp = 0, vnc_off = 0;

    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (a[0] != '-' || !a[1]) { rom = a; continue; }
        while (*a == '-') a++;
        if (!strcmp(a, "h") || !strcmp(a, "help")) { usage(stdout); return 0; }
        else if (!strcmp(a, "version") || !strcmp(a, "V")) { printf("VNES emulator version %s\n", VNES_VERSION); return 0; }
        else if (!strcmp(a, "drive")) { char *s = strdup(need_arg(&i, argc, argv, a)); drive_parse(s, &rom); }
        else if (!strcmp(a, "midi")) { midi_open(need_arg(&i, argc, argv, a)); snprintf(nd_id[ND_MIDI], 32, "usb-midi"); }
        else if (!strcmp(a, "nodefaults")) no_defaults = 1;
        else if (!strcmp(a, "sd")) sd_attach(need_arg(&i, argc, argv, a), 0);
        else if (!strcmp(a, "rom") || !strcmp(a, "cartridge")) rom = need_arg(&i, argc, argv, a);
        else if (!strcmp(a, "audiodev")) audiodev_parse(strdup(need_arg(&i, argc, argv, a)));
        else if (!strcmp(a, "name")) { name_opt = strdup(need_arg(&i, argc, argv, a)); name_opt[strcspn(name_opt, ",")] = 0; }
        else if (!strcmp(a, "S")) freeze = 1;
        else if (!strcmp(a, "snapshot")) snap_tmp = 1;
        else if (!strcmp(a, "snapshot-dir")) snapdir_opt = need_arg(&i, argc, argv, a);
        else if (!strcmp(a, "loadvm")) loadvm_tag = need_arg(&i, argc, argv, a);
        else if (!strcmp(a, "nographic")) { nographic = 1; display_none = 1; }
        else if (!strcmp(a, "display")) {
            char *d = need_arg(&i, argc, argv, a);
            if (!strcmp(d, "none")) display_none = 1;
            else if (!strncmp(d, "vnc=", 4)) vnc_spec = d + 4;
            else logmsg("warning: -display %s is not supported (VNES is VNC only), ignoring", d);
        }
        else if (!strcmp(a, "vnc")) {
            char *d = need_arg(&i, argc, argv, a);
            if (!strcmp(d, "none")) vnc_off = 1;
            else {
                if (strstr(d, ",password") || strstr(d, ",sasl") || strstr(d, ",tls"))
                    die("-vnc: password/TLS/SASL authentication is not supported; bind to localhost and use an SSH tunnel");
                vnc_spec = strdup(d);
                char *comma = strchr(vnc_spec, ',');
                if (comma) *comma = 0;
            }
        }
        else if (!strcmp(a, "monitor")) { if (nmon < 8) mon_specs[nmon++] = need_arg(&i, argc, argv, a); }
        else if (!strcmp(a, "pidfile")) pidfile = need_arg(&i, argc, argv, a);
        else if (!strcmp(a, "keymap")) keymap = need_arg(&i, argc, argv, a);
        else if (!strcmp(a, "scale")) {
            g_scale = atoi(need_arg(&i, argc, argv, a));
            if (g_scale < 1 || g_scale > 6) die("-scale must be between 1 and 6");
        }
        else if (!strcmp(a, "sram")) sram_opt = need_arg(&i, argc, argv, a);
        else if (!strcmp(a, "bios")) bios_opt = need_arg(&i, argc, argv, a);
        else if (!strcmp(a, "palette")) palette_opt = need_arg(&i, argc, argv, a);
        else if (!strcmp(a, "keyhold")) {
            key_hold = atoi(need_arg(&i, argc, argv, a));
            if (key_hold < 0 || key_hold > 30) die("-keyhold must be between 0 and 30 frames");
        }
        else if (!strcmp(a, "speed")) {
            char *s = need_arg(&i, argc, argv, a);
            speed = !strcmp(s, "max") ? 0 : atof(s);
            if (strcmp(s, "max") && (speed <= 0 || speed > 100)) die("-speed must be between 0.01 and 100, or 'max'");
        }
        else if (!strcmp(a, "machine")) {
            char *s = strdup(need_arg(&i, argc, argv, a));
            machine_parse(s);
            free(s);
        }
        else if (!strcmp(a, "device")) {
            char *d = need_arg(&i, argc, argv, a), err[256];
            if (!strcmp(d, "help") || !strcmp(d, "?")) { fputs(DEVICE_LIST_HELP, stdout); return 0; }
            char name[64];
            snprintf(name, sizeof name, "%.*s", (int)strcspn(d, ","), d);
            if (!strcmp(name, "sd-card")) { sd_dev = d; continue; }
            if (!device_known(name)) logmsg("note: -device %s is not available on this machine, ignored (try -device help)", name);
            else {
                int r = device_add(d, err, sizeof err);
                if (r < 0) die("-device %s: %s", d, err);
                if (r > 0) { fputs(DEVICE_PROPS_HELP, stdout); return 0; }
            }
        }
        else if (!strcmp(a, "no-reboot") || !strcmp(a, "enable-kvm") ||
                 !strcmp(a, "no-shutdown")) { /* accepted for QEMU muscle memory */ }
        else if (!strcmp(a, "m") || !strcmp(a, "smp") || !strcmp(a, "cpu") || !strcmp(a, "serial") ||
                 !strcmp(a, "parallel") || !strcmp(a, "rtc") || !strcmp(a, "boot") || !strcmp(a, "vga") ||
                 !strcmp(a, "k") || !strcmp(a, "accel") || !strcmp(a, "D") ||
                 !strcmp(a, "d") || !strcmp(a, "L") || !strcmp(a, "global")) {
            char *v = need_arg(&i, argc, argv, a);
            logmsg("note: -%s %s is accepted but has no effect on an NES", a, v);
        }
        else die("unknown option '-%s' (try -help)", a);
    }
    if (sd_dev) {
        char err[256];
        if (nespc_device_add(sd_dev, err, sizeof err)) die("-device %s: %s", sd_dev, err);
    }
    for (int k = 0; !no_defaults && k < ND_SD; k++)          /* the adapter's devices are on by default */
        if (!nd_id[k][0]) snprintf(nd_id[k], sizeof nd_id[k], "%s", nd_driver[k]);
    if (!rom) { usage(stderr); return 1; }

    signal(SIGINT, onsig);
    signal(SIGTERM, onsig);
    signal(SIGPIPE, SIG_IGN);

    if (!machine_set) machine = detect_machine(rom);
    if (machine == MACH_GBA) {
        if (zapper[0].present || zapper[1].present) die("-device zapper-light-gun is an NES peripheral and cannot be used with the Game Boy Advance");
        if (!bios_opt) die("the Game Boy Advance needs its BIOS to start: use -bios gba_bios.bin (16384 bytes)");
        ga_load_rom(rom);
        ga_load_bios(bios_opt);
        if (palette_opt) logmsg("note: -palette only applies to the original Game Boy, ignored");
        g_fbw = 240; g_fbh = 160;
        static const uint32_t ga_no_pal[64];                 /* direct colour: the palette is only a placeholder for the VNC colour table */
        cur_fb = NULL; cur_pal = ga_no_pal; cur_fb32 = ga_fb;
        g_fps = GA_CLK / GA_FRAME_CYC;
        g_frame_ns = (uint64_t)(GA_FRAME_CYC * 1e9 / GA_CLK + 0.5);
        default_binds();
        {   /* shoulder buttons: player 2 slot, A = L, B = R (U / I and Page Up / Page Down) */
            bind_add(1, BTN_A, 'u'); bind_add(1, BTN_A, 0xff55);
            bind_add(1, BTN_B, 'i'); bind_add(1, BTN_B, 0xff56);
        }
        if (keymap) apply_keymap(keymap);
        ga_power();
    } else if (machine == MACH_GB) {
        if (zapper[0].present || zapper[1].present)
            die("-device zapper-light-gun is an NES peripheral and cannot be used with the Game Boy (-machine dmg)");
        if (!bios_opt) die("the Game Boy needs a boot ROM to start: use -bios dmg_boot.bin (256 bytes) or a Game Boy Color boot ROM (2304 bytes)");
        {
            FILE *t = fopen(rom, "rb");
            uint8_t magic[4] = {0};
            if (t) { if (fread(magic, 1, 4, t) != 4) magic[0] = 0; fclose(t); }
            if (!memcmp(magic, "NES\x1a", 4)) die("'%s' is an NES image, but -machine selects the Game Boy", rom);
        }
        gb_load_rom(rom);
        gb_load_bios(bios_opt);
        if (gb_want == 2 && !gb_cgb_hw) die("-machine gbc needs a Game Boy Color boot ROM (2304 bytes), but '%s' is a %d byte DMG boot ROM", bios_opt, gb_bios_size);
        if (gb_want == 1 && gb_cgb_hw) die("-machine dmg needs a 256 byte DMG boot ROM; '%s' is a Game Boy Color boot ROM (use -machine gbc)", bios_opt);
        if (!gb_cgb_hw && gb_rom[0x143] == 0xC0) logmsg("warning: this cartridge is Game Boy Color only; a DMG boot ROM cannot run it (use -machine gbc with a 2304 byte boot ROM)");
        gb_set_palette(palette_opt);
        if (sram_opt && strcmp(sram_opt, "none") && !gb_cram_size) gb_cram_size = 8192;   /* -sram forces 8 KiB of cart RAM */
        g_fbw = 160; g_fbh = 144;
        cur_fb = G.fb; cur_pal = gb_pal64;
        g_fps = 4194304.0 / GB_FRAME_CYC;
        g_frame_ns = (uint64_t)(GB_FRAME_CYC * 1e9 / 4194304.0 + 0.5);
        default_binds();
        if (keymap) apply_keymap(keymap);
        gb_power();
    } else {
        if (bios_opt) logmsg("note: -bios %s is accepted but has no effect on an NES", bios_opt);
        if (palette_opt) logmsg("note: -palette only applies to the Game Boy, ignored");
        load_rom(rom);
        nes_set_region(nes_region_set ? nes_pal_opt : hdr_pal);
        if (!nes_pal && !nes_region_set && name_looks_pal(rom))
            logmsg("note: the file name looks like a PAL release but its header says NTSC; add -machine nes-pal if it runs too fast");
        cur_fb = S.fb; cur_pal = nes_rgb;
        default_binds();
        if (keymap) apply_keymap(keymap);
        console_power();
    }
    sram_setup(sram_opt);
    audio_setup();

    const char *base = strrchr(rom, '/');
    base = base ? base + 1 : rom;
    if (name_opt) snprintf(g_name, sizeof g_name, "%s", name_opt);
    else snprintf(g_name, sizeof g_name, "VNES (%s)", base);

    /* snapshot storage */
    if (!snap_tmp) {
        if (snapdir_opt) snprintf(snapdir, sizeof snapdir, "%s", snapdir_opt);
        else snprintf(snapdir, sizeof snapdir, "%s.snapshots", rom);
        if ((mkdir(snapdir, 0755) && errno != EEXIST) || access(snapdir, W_OK)) {
            if (snapdir_opt) die("cannot use snapshot directory '%s': %s", snapdir, strerror(errno));
            snprintf(snapdir, sizeof snapdir, "./%s.snapshots", base);
            if ((mkdir(snapdir, 0755) && errno != EEXIST) || access(snapdir, W_OK)) snap_tmp = 1;
        }
    }
    if (snap_tmp) {
        snprintf(snapdir, sizeof snapdir, "/tmp/vnes-snap-XXXXXX");
        if (!mkdtemp(snapdir)) die("cannot create temporary snapshot directory: %s", strerror(errno));
        snap_is_tmp = 1;
    }

    /* monitors */
    if (!nmon && (isatty(0) || nographic)) mon_specs[nmon++] = "stdio";
    for (int i = 0; i < nmon; i++) mon_setup(mon_specs[i]);

    /* VNC */
    if (!vnc_off && (vnc_spec || !display_none)) {
        vnc_listen(vnc_spec ? vnc_spec : "127.0.0.1:0");
        logmsg("VNC server running on %s (display :%d)", vnc_addr, atoi(strrchr(vnc_addr, ':') + 1) - 5900);
    }
    if (pidfile) {
        FILE *f = fopen(pidfile, "w");
        if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
    }

    if (loadvm_tag) {
        char err[1200];
        if (do_loadvm(loadvm_tag, err, sizeof err)) die("-loadvm: %s", err);
    }
    if (machine == MACH_GBA)
        logmsg("%s: Game Boy Advance, ROM %zu KiB, save: %s, snapshots in %s", base, ga_rom_size / 1024, ga_save_names[ga_save_type], snapdir);
    else if (machine == MACH_GB)
        logmsg("%s: Game Boy%s, %s, ROM %zu KiB, cart RAM %zu KiB, snapshots in %s", base, gb_cgb_hw ? " Color (CGB)" : " (DMG)", gb_mapper_name(), gb_rom_size / 1024,
               gb_cram_size / 1024, snapdir);
    else
        logmsg("%s: mapper %d, PRG %zu KiB, CHR %zu KiB%s, %s, snapshots in %s", base, mapper_id, prg_size / 1024,
               chr_is_ram ? (size_t)8 : chr_size / 1024, chr_is_ram ? " RAM" : "", nes_pal ? "PAL (50 Hz)" : "NTSC (60 Hz)", snapdir);

    running = !freeze;
    next_frame_ns = now_ns();

    /* main loop */
    while (!g_quit) {
        uint64_t now = now_ns();
        if (running) {
            if (speed == 0) { run_one_frame(); next_frame_ns = now; }
            else if (now >= next_frame_ns) {
                run_one_frame();
                next_frame_ns += (uint64_t)((double)g_frame_ns / speed);
                if (now > next_frame_ns + 5 * g_frame_ns) next_frame_ns = now;
            }
        }
        int timeout;
        if (!running) timeout = 200;
        else if (speed == 0) timeout = 0;
        else {
            now = now_ns();
            timeout = next_frame_ns > now ? (int)((next_frame_ns - now + 999999) / 1000000) : 0;
        }

        struct pollfd pf[64];
        enum { T_VL, T_ML, T_MON, T_VC };
        struct { int type; void *p; } own[64];
        int np = 0;
        if (vnc_fd >= 0) { pf[np] = (struct pollfd){vnc_fd, POLLIN, 0}; own[np].type = T_VL; own[np].p = NULL; np++; }
        for (int i = 0; i < nmlis; i++) { pf[np] = (struct pollfd){mlis[i].fd, POLLIN, 0}; own[np].type = T_ML; own[np].p = &mlis[i]; np++; }
        for (int i = 0; i < MAX_MON; i++)
            if (mons[i]) { pf[np] = (struct pollfd){mons[i]->fd, POLLIN, 0}; own[np].type = T_MON; own[np].p = mons[i]; np++; }
        for (int i = 0; i < MAX_VC; i++)
            if (vcs[i]) {
                short ev = POLLIN;
                if (vcs[i]->outlen > vcs[i]->outoff) ev |= POLLOUT;
                pf[np] = (struct pollfd){vcs[i]->fd, ev, 0}; own[np].type = T_VC; own[np].p = vcs[i]; np++;
            }
        int r = poll(pf, (nfds_t)np, timeout);
        if (r > 0) {
            for (int i = 0; i < np; i++) {
                if (!pf[i].revents) continue;
                switch (own[i].type) {
                case T_VL: vnc_accept(); break;
                case T_ML: mon_accept(own[i].p); break;
                case T_MON: mon_input(own[i].p); break;
                case T_VC: {
                    VncClient *c = own[i].p;
                    int bad = 0;
                    if (pf[i].revents & POLLIN) bad = vc_read(c) < 0;
                    else if (pf[i].revents & (POLLHUP | POLLERR)) bad = 1;
                    if (!bad && (pf[i].revents & POLLOUT)) bad = vc_flush(c) < 0;
                    if (bad) vc_close(c);
                    break;
                }
                }
            }
        }
        vnc_updates();
        sram_tick(now_ns());
    }

    for (int i = 0; i < nmlis; i++) {
        close(mlis[i].fd);
        if (mlis[i].path[0]) unlink(mlis[i].path);
    }
    sram_flush();
    sd_close();
    audio_shutdown();
    cleanup_tmp_snapshots();
    if (pidfile) unlink(pidfile);
    return 0;
}
