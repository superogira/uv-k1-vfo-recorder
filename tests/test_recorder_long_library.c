/* Host simulation of the production Library source. No radio or firmware calls. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#define HOST_TEST
#include "../src/recorder_long_library.c"

static uint8_t nor[0x102000];
static unsigned erase_count, erase_log[31], status, op, pos, address, rx, masked;
static unsigned wren_count, clock_count, reads_at_change, change_addr, changes;
static unsigned fail_erase, busy_erase, power_cut, dac_cr, dac_dhr, moder, rcc;
static unsigned sample_count, opens, pcm[10000];
static bool selected, rx_pending, speaker;
static jmp_buf fatal;
static char screen[24], displayed_slot[8];
static unsigned ui_mode, ui_step;

static uint32_t clock_mock(void) { clock_count += 240; return clock_count; }
static uint8_t key(void)
{
    assert(!masked && !selected);
    if (!ui_mode) return APP_KEY_INVALID;
    if (!strcmp(screen, "READY") || !strcmp(screen, "VRM1")) {
        if (ui_step == 0) { ++ui_step; return APP_KEY_STAR; }
        if (ui_step >= 2) { ++ui_step; return (ui_step & 1u) ? APP_KEY_EXIT : APP_KEY_INVALID; }
    }
    if (!strcmp(screen, "SLOT M? CLEAR")) {
        assert(!strcmp(displayed_slot, "S3"));
        if (ui_step == 1) {
            ++ui_step;
            return ui_mode == 2 ? APP_KEY_MENU : APP_KEY_INVALID;
        }
        if (ui_step == 2) {
            ++ui_step;
            return ui_mode == 3 ? APP_KEY_EXIT : APP_KEY_MENU;
        }
    }
    return APP_KEY_INVALID;
}
static void delay(uint32_t ms) { assert(!selected && !masked); clock_count += ms * 48000u; }
static void noop(void) {}
static void af(uint8_t mode) { assert(mode == APP_AF_MUTE); }
static void audio(bool on) { assert(!selected); speaker = on; if (on) ++opens; }
static uint64_t division(uint32_t n, uint32_t d) { return n / d; }
static void print(const char *s, uint8_t x, uint8_t y, uint8_t line)
{
    (void)x; (void)y;
    if (line == 3) snprintf(screen, sizeof screen, "%s", s);
    if (line == 2) snprintf(displayed_slot, sizeof displayed_slot, "%s", s);
}
static void blit(uint8_t p) { assert(p == 8 && !selected); }
static void freq(uint32_t f, uint8_t x, uint8_t y) { (void)f; (void)x; (void)y; }
static uint32_t stack_free(void) { return 4000; }
static const app_api_t api = {
    .abi_major = APP_ABI_MAJOR, .api_level = 3, .api_size = sizeof(app_api_t),
    .sys_edition = "Fusion", .sys_version = "F4HWN v7.0.0", .display_clear = noop,
    .print_bold = print, .get_key = key, .delay_ms = delay, .backlight_on = noop,
    .cycles_48mhz = clock_mock, .sys_stack_free_now = stack_free, .draw_frequency = freq,
    .audio_path = audio, .set_af = af, .uidivmod = division, .blit_page = blit
};

uint32_t library_host_irq_save(void) { assert(!masked); masked = 1; return 0; }
void library_host_irq_restore(uint32_t pm) { assert(masked); masked = pm; }
_Noreturn void library_host_blocked(void) { longjmp(fatal, 1); }
uint32_t library_host_read32(uint32_t addr)
{
    switch (addr) {
    case RCC + 0x34: case RCC + 0x38: case DMA + 0x44: case DMA + 0x58: return 1;
    case RCC + 0x3c: return rcc;
    case RCC + 0x40: return 1u << 9;
    case GPIO: return moder;
    case GPIO + 0x10: case GPIO + 0x14: return selected ? 0 : CS;
    case GPIO + 0x20: return 0x998;
    case SPI: return 0x347;
    case SR: return 2u | rx_pending;
    case DR: assert(rx_pending); rx_pending = false; return rx;
    case 0x40012408u: return 0x000e0001u;
    case DAC_CR: return dac_cr;
    case DAC_DHR: return dac_dhr;
    default: return 0;
    }
}
void library_host_write32(uint32_t addr, uint32_t value)
{
    if (addr == GPIO + 0x28u) {
        assert(!selected && masked && value == CS && !speaker);
        selected = true; op = pos = address = 0;
    } else if (addr == GPIO + 0x18u) {
        assert(selected && masked && value == CS && !rx_pending);
        selected = false;
        if (op == WREN) { assert(pos == 1 && !status); status = 2; ++wren_count; }
        if (op == ERASE) {
            assert(pos == 4 && status == 2 && erase_count < 31);
            assert(address >= slot_base(1) + 0x1000 && address < slot_base(4) + RL_SLOT_SIZE);
            erase_log[erase_count++] = address;
            if (power_cut == erase_count) longjmp(fatal, 2);
            if (busy_erase == erase_count) { status = 1; return; }
            status = 0;
            memset(nor + address, 0xff, RL_SECTOR_SIZE);
            if (fail_erase == erase_count) nor[address] = 0;
        }
    } else if (addr == RCC + 0x3c) rcc = value;
    else if (addr == GPIO) moder = value;
    else if (addr == DAC_CR) dac_cr = value;
    else if (addr == DAC_DHR) {
        if (speaker) { assert(sample_count < sizeof pcm / sizeof pcm[0]); pcm[sample_count++] = value; }
        dac_dhr = value;
    } else assert(0);
}
void library_host_write8(uint32_t addr, uint8_t v)
{
    assert(addr == DR && selected && masked && !rx_pending);
    rx_pending = true; rx = 0;
    if (!pos) {
        op = v;
        assert(op == READ || op == SR1 || op == SR2 || op == CONFIG || op == JEDEC || op == WREN || op == ERASE);
    } else if (op == READ || op == ERASE) {
        if (pos <= 3) {
            address = (address << 8) | v;
            if (pos == 3 && op == READ && address == change_addr && ++changes == reads_at_change)
                nor[address] ^= 1u;
        } else {
            assert(op == READ && address + pos - 4 < sizeof nor && !status);
            rx = nor[address + pos - 4];
        }
    } else if (op == SR1) rx = status;
    else if (op == JEDEC) { const unsigned id[] = {0, 0x85, 0x20, 0x15}; assert(pos <= 3); rx = id[pos]; }
    ++pos;
}

static uint32_t reference_crc(const uint8_t *p, unsigned n)
{
    uint32_t c = UINT32_MAX;
    while (n--) { c ^= *p++; for (unsigned i = 0; i < 8; ++i) c = (c & 1u) ? (c >> 1) ^ 0xedb88320u : c >> 1; }
    return ~c;
}
static void words(uint32_t addr, const uint32_t *v, unsigned n)
{
    for (unsigned i = 0; i < n; ++i)
        for (unsigned j = 0; j < 4; ++j) nor[addr + i*4 + j] = (uint8_t)(v[i] >> (j*8));
    uint32_t crc = reference_crc(nor + addr, n * 4);
    for (unsigned j = 0; j < 4; ++j) nor[addr + n*4 + j] = (uint8_t)(crc >> (j*8));
}
static void fmp(uint32_t addr, uint32_t gen, unsigned slot)
{
    uint32_t fields[] = {0x33504d46, gen, 0x1d800, 0xabcd1234, 0xff000000u | ((slot ^ 255u) << 8) | slot};
    words(addr, fields, 5);
}
static void reset(void)
{
    memset(nor, 0xff, sizeof nor); memset(erase_log, 0, sizeof erase_log);
    erase_count = status = op = pos = address = rx = masked = wren_count = clock_count = 0;
    reads_at_change = change_addr = changes = fail_erase = busy_erase = power_cut = 0;
    dac_cr = 0; dac_dhr = 837; moder = 0xa5a5a16a; rcc = 1u << 14;
    sample_count = opens = 0; selected = rx_pending = speaker = false;
    ui_mode = ui_step = 0; screen[0] = displayed_slot[0] = 0;
    fmp(MARKER_A, 0, 0);
}
static void long_clip(unsigned slot, unsigned samples)
{
    uint32_t base = slot_base(slot), bytes = (samples + 1u)/2u;
    const uint32_t man[] = {RL_MANIFEST_MAGIC, 2, base, base + 0x2000, 122880, 4000, 1};
    words(base + 0x1000, man, 7); nor[base + 0x1100] = 0xa5;
    for (unsigned i = 0; i < bytes; ++i) nor[base + 0x2000 + i] = (uint8_t)(i*13u + 7u);
    if (samples & 1u) nor[base + 0x2000 + bytes - 1] &= 15u;
    const uint32_t m[] = {RL_METADATA_MAGIC, 2, base, samples, bytes, 4000, 14550000,
                         reference_crc(nor + base + 0x2000, bytes)};
    words(base + 0x1200, m, 8); nor[base + 0x1300] = 0xa5;
}
static void legacy_clip(unsigned slot, unsigned i)
{
    uint32_t base = slot_base(slot), desc = base + 0x1200u + i*0x200u, data = base + 0x2000u + i*0x4000u;
    const uint32_t man[] = {0x314d5256, 1, 7, base+0x1200, 0x200, base+0x2000, 0x4000, 16000, 8000, 1};
    words(base + 0x1000, man, 10); nor[base + 0x1100] = 0xa5;
    const uint32_t intent[] = {0x31495256, 1, i+1}; words(desc, intent, 3);
    for (unsigned j = 0; j < 2048; ++j) nor[data+j] = (uint8_t)(j*11u);
    const uint32_t meta[] = {0x31435256, 1, i+1, 4096, 8000, 2048, 14550000, 0, 0, reference_crc(nor+data,2048)};
    words(desc + 256, meta, 10); nor[data + 0x3f00] = 0xa5;
}
static reader_t reader(void) { reader_t r = {.a = &api}; return r; }
static void exact_erase(unsigned slot)
{
    assert(erase_count == 31 && wren_count == 31);
    uint32_t b = slot_base(slot);
    for (unsigned i = 0; i < 30; ++i) assert(erase_log[i] == b + (i + 2)*4096u);
    assert(erase_log[30] == b + 4096);
    for (unsigned i = 0; i < RL_SLOT_SIZE; ++i) assert(nor[b+i] == 255);
    assert(nor[slot_base(slot == 1 ? 4 : 1)] == 0x42);
    assert(nor[MARKER_A] == 0x46);
}
static void playback_cases(void)
{
    unsigned b = slot_base(4);
    reset(); long_clip(4, 4097); reader_t r = reader(); clip_t m;
    assert(ownership(&r,b) == 2 && metadata(&r,b,&m));
    assert(play(&r,b,&m,1)); assert(opens == 3 && sample_count == 4097);
    uint16_t steps[89]; expand_steps(steps);
    const int8_t ix[] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};
    adpcm_t codec; adpcm_init(&codec, steps, ix);
    for (unsigned i = 0; i < m.samples; ++i) {
        unsigned code = nor[b+0x2000+i/2] >> ((i&1)*4);
        assert(pcm[i] == adpcm_decode(&codec, (uint8_t)code));
    }
    assert(!speaker && !dac_cr && dac_dhr == 837 && rcc == (1u<<14) && moder == 0xa5a5a16a);
    reset(); long_clip(4,4097); r = reader(); assert(metadata(&r,b,&m));
    nor[b+0x2000] ^= 1; assert(!play(&r,b,&m,1) && !opens);
    reset(); long_clip(4,4097); r = reader(); assert(metadata(&r,b,&m));
    change_addr = b+0x2000+1024; reads_at_change = 2;
    assert(!play(&r,b,&m,1) && opens == 1 && sample_count == 2048);
    reset(); long_clip(4,4097); r = reader(); assert(metadata(&r,b,&m));
    nor[b+0x2000+2049] = 0; assert(!play(&r,b,&m,1) && !opens);
    reset(); long_clip(4,4097); r = reader(); assert(metadata(&r,b,&m));
    dac_cr = 1; assert(!play(&r,b,&m,1) && !opens);
}
static void reclaim_cases(void)
{
    for (unsigned slot = 1; slot <= 4; ++slot) {
        reset(); long_clip(slot, 31); nor[slot_base(slot == 1 ? 4 : 1)] = 0x42;
        reader_t r = reader(); assert(reclaim(&r,slot,2)); exact_erase(slot);
    }
    for (unsigned slot = 3; slot <= 4; ++slot) {
        reset(); for (unsigned clip = 0; clip < 7; ++clip) legacy_clip(slot,clip); nor[slot_base(1)] = 0x42;
        reader_t r = reader(); assert(reclaim(&r,slot,1)); exact_erase(slot);
    }
    for (unsigned i=0;i<9;++i) {
        reset(); legacy_clip(3,0); reader_t r = reader(); unsigned b=slot_base(3);
        switch(i) {
        case 0: nor[b+0x2000] ^= 1; break; /* payload CRC */
        case 1: nor[b+0x2800] = 0; break; /* reserved gap */
        case 2: legacy_clip(3,2); break; /* non-dense */
        case 3: nor[b+0x5f00] = 0xff; break; /* uncommitted */
        case 4: nor[b+0x1101] = 0; break; /* seal tail */
        case 5: nor[b] = 0; break; /* firmware header */
        case 6: nor[b+0x1e000] = 0; break; /* slot tail */
        case 7: nor[b+0x1300+40] ^= 1; break; /* metadata CRC */
        case 8: nor[b+0x1200+12] ^= 1; break; /* intent CRC */
        }
        assert(!reclaim(&r,3,1) && !wren_count);
    }
    for (unsigned i = 0; i < 7; ++i) {
        reset(); long_clip(3,31); reader_t r = reader(); unsigned b = slot_base(3);
        switch (i) {
        case 0: nor[b+0x2000] ^= 1; break;
        case 1: nor[b+0x2000+15] |= 0x80; break;
        case 2: nor[b+0x2000+16] = 0; break;
        case 3: nor[b+0x3000] = 0; break;
        case 4: nor[b+0x1200+32] ^= 1; break;
        case 5: nor[b+0x1300] = 0xff; break;
        case 6: nor[b+0x1400] = 0; break;
        }
        assert(!reclaim(&r,3,2) && !wren_count);
    }
    for (unsigned i=0;i<6;++i) {
        reset(); long_clip(3,2); reader_t r = reader();
        switch(i) {
        case 0: fmp(MARKER_A,1,3); fmp(MARKER_B,2,0); break;
        case 1: fmp(MARKER_B,1,2); break;
        case 2: fmp(MARKER_B,8,0); break;
        case 3: nor[MARKER_B+256]=0; break;
        case 4: fmp(MARKER_A,1,0); break;
        case 5: nor[MARKER_A+20]^=1; break;
        }
        assert(!reclaim(&r,3,2) && !wren_count);
    }
    for (unsigned mode = 0; mode < 3; ++mode) {
        reset(); long_clip(3,2); reader_t r = reader(); unsigned b = slot_base(3);
        if (mode==0) fail_erase=2; else if (mode==1) busy_erase=2; else power_cut=2;
        int code = setjmp(fatal);
        if (!code) { (void)reclaim(&r,3,2); assert(0); }
        assert(code == (mode==2 ? 2 : 1) && erase_count == 2 && wren_count == 2);
        assert(nor[b+0x1000] == 0x56 && nor[b+0x1100] == 0xa5); /* header last */
    }
    for (unsigned mode=1;mode<=3;++mode) {
        reset(); legacy_clip(3,0); ui_mode=mode; app_main(&api);
        assert(erase_count == (mode==1 ? 31u : 0u));
    }
}
int main(void)
{
    assert(reference_crc((const uint8_t *)"123456789",9)==0xcbf43926u);
    if (ENABLE_PLAY) playback_cases();
    if (ENABLE_CLEAR) reclaim_cases();
    puts("long Library simulation passed"); return 0;
}
