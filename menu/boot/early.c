/* The early hook: the very first thing Nintendo's firmware runs (its start-up at LVC 0x40, right after the vectors;
 * stage 2 enters at 0, which branches there). One ARM branch at 0x40 comes here; the two pieces at 0x50408 and 0x50c9c overlap
 * stock NFC data. Run from scratch RAM so both can be restored before returning to Nintendo.
 *
 * Nothing of Nintendo's firmware has run yet: stage 2 has set the clocks and done the UIC handshake, the MMU and the
 * caches are off. On an Active or TV start with A held, the kernel is read from a Wii U install's bundle
 * in the bank that runs, if there is one, else
 * from its slot (flash 0xB2000: header {"GPST", size, crc32}, the image from 0xB3000, linked at RAM 0x10000), checked, and
 * started with r0 = "WOWL" (flash in 4-byte address mode; state 11 reserved for stock standby setup). In every
 * other case (no A, no valid kernel, anything unexpected) this returns, the displaced instruction runs, and Nintendo's
 * firmware starts exactly as it would have (stock).
 *
 * The SPI controller and its DMA as the kernel's spi.c drives them (proven on the pad): with the caches off, DMA goes
 * straight to and from RAM. */
typedef unsigned int u32; typedef unsigned char u8;
#define REG(a)   (*(volatile u32 *)(a))
#define UIC_CS   0xf00050fcu
#define FL_CS    0xf00050f8u
#define SYS_HDR  0x000b2000u
#define SYS_IMG  0x000b3000u
#define SYS_END  0x000d2000u
#define SYS_RAM  0x00010000u
#define KMENU_HDR 0x00010000u                       /* the kernel's menu (kernel/src/app.c) */
#define SELECTOR 0x0000f000u                        /* the bank stage 2 started: 1 = Product2, else Product1 */
#define BUNDLE   0x002c9000u                        /* a Wii U install's bundle, in that bank (installer):
                                                       the kernel's slot at +0, the menu's at +KB_MENU */
#define KB_MENU  0x00020000u
#define SYS_MAGIC 0x54535047u                       /* "GPST" */
#define BUF      0x00341000u                        /* (where the loader runs later: free memory to Nintendo's firmware,
                                                       which has not started yet; 4 KB, its stack above, to 0x343000) */
#define ACTIVE   0u
#define TV       9u

void early_main(void);
static void boot_kernel(u32 request);
#define FAR __attribute__((noinline, section(".text.far")))

/* the entry (ARM): a stack of our own, the check, then Nintendo's first instruction and on to its second */
__attribute__((naked, target("arm"), section(".text.entry"))) void early_entry(void) {
    __asm__ volatile(
        "ldr   r0, =0x00343000\n"                  /* everything stage 2 left in the registers kept, sp too */
        "stmdb r0!, {r1-r12, lr}\n"
        "str   sp, [r0, #-4]!\n"
        "mov   sp, r0\n"
        /* Linked at 0x340000. Copy the page containing both pieces, including the gap between them.
           Stage 2 leaves the caches off. Branch to the relocated continuation before calling C. */
        "adr   r1, early_entry\n"
        "mov   r2, #0x340000\n"
        "add   r3, r2, #4096\n"
        "1: ldr r0, [r1], #4\n"
        "str   r0, [r2], #4\n"
        "cmp   r2, r3\n"
        "blo   1b\n"
        "mcr   p15, 0, r0, c7, c10, 4\n"           /* drain writes before fetching the copy */
        "mcr   p15, 0, r0, c7, c5, 0\n"
        "ldr   pc, =2f\n"
        "2: blx early_main\n"
        "mcr   p15, 0, r0, c7, c5, 0\n"           /* stock code restored in RAM */
        "mov   r0, sp\n"
        "ldr   sp, [r0], #4\n"
        "ldmia r0, {r1-r12, lr}\n"
        "mov   r0, #0xdf\n"                         /* (LVC 0x40: mov r0, #0xdf, displaced by the branch here) */
        "mov   pc, #0x44\n"
        ".ltorg\n");
}

__attribute__((noinline, target("arm"))) static void dcache_flush(void) {                    /* (whether or not stage 2 left the D-cache on: cleaned, then dropped) */
    __asm__ volatile("1: mrc p15, 0, apsr_nzcv, c7, c14, 3\n bne 1b\n mcr p15, 0, %0, c7, c6, 0\n mcr p15, 0, %0, c7, c10, 4"
                     :: "r"(0) : "memory", "cc");
}
FAR static int until(volatile u32 *r, u32 bit, u32 want) { /* 0 once (*r & bit) == want, -1 if it never is */
    for (u32 t = 0; t < 4000000; t++) if ((*r & bit) == want) return 0;
    return -1;
}
static int dma(volatile u32 *d, u32 mode, u32 addr, u32 n) {   /* d: DMA channel 0 */
    dcache_flush();
    d[0] = 2; d[1] = mode; d[2] = 0; d[3] = 0; d[4] = n - 1; d[5] = addr; d[0] = 1;
    int e = until(d, 1, 0);
    d[0] = 2;
    dcache_flush();
    return e;
}
static void spin(u32 n) {
    __asm__ volatile("1: subs %0, #1\n bne 1b" : "+l"(n) :: "cc", "memory");
}
/* one transaction: cs down, nout bytes from out, then nin bytes to in, cs up */
static int xfer(u32 cs, const u8 *out, u32 nout, u32 in, u32 nin) {
    volatile u32 *sp = (volatile u32 *)0xf0004400u, *d = (volatile u32 *)0xf0004040u;
    d[-16] |= 0x8003;                                /* (0xF0004000: DMA on) */
    sp[0] = 0x8018; REG(cs) = 0xc200;
    sp[1] &= ~0x202u;
    sp[6] |= 0x80;
    int e = dma(d, 5, (u32)out, nout);
    if (!e) e = until(sp + 2, 0x80, 0x80);
    sp[2] = 0x80; sp[6] &= ~0x80u;
    if (!e && nin) {
        sp[1] |= 0x40; spin(12000); sp[1] &= ~0x40u;
        sp[1] |= 0x2;
        sp[8] = nin;                                 /* (at most 4 KB at a time: flash() asks so) */
        e = dma(d, 4, in, nin);
        sp[8] = 0;
    }
    sp[1] |= 0x200; REG(cs) = 0xc300;
    return e;
}
FAR static int flash(u32 addr, u32 to, u32 n) {         /* (4-byte addresses: early_main sets the flash so, as the kernel does) */
    u8 c[8] __attribute__((aligned(4)));
    while (n) {
        u32 k = n < 4096 ? n : 4096;
        c[0] = 0x03; c[1] = (u8)(addr >> 24); c[2] = (u8)(addr >> 16); c[3] = (u8)(addr >> 8); c[4] = (u8)addr;
        if (xfer(FL_CS, c, 5, to, k)) return -1;
        addr += k; to += k; n -= k;
    }
    return 0;
}
static u32 crc32(u32 c, const u8 *p, u32 n) {   /* (c: ~0 to start, the running value after; ~ at the end) */
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1; }
    return c;
}

__attribute__((noinline, noreturn, naked, target("arm"), section(".text.far"))) static void start_kernel(void) {   /* I-cache dropped, then in */
    __asm__ volatile("mov r0, #0\n mcr p15, 0, r0, c7, c5, 0\n ldr r0, =0x4c574f57\n mov pc, #0x00010000\n .ltorg");   /* "WOWL", SYS_RAM */
}

/* the SPI controller and DMA as stage 2 left them, given back on the way to Nintendo's start (its drivers take them
   as they find them) */
static u32 saved[10];                              /* NOLOAD in scratch RAM, filled before first use */
static const unsigned short regs[10] = { 0x4000, 0x4400, 0x4404, 0x4418, 0x4420,
                                         0x4040, 0x4044, 0x4050, 0x4054, 0x50fc };
static void save(void) { for (int i = 0; i < 10; i++) saved[i] = REG(0xf0000000u + regs[i]); }
static void restore(void) { for (int i = 9; i >= 0; i--) if (i != 5) REG(0xf0000000u + regs[i]) = saved[i]; }

__attribute__((noinline)) static u32 boot_request(void) {
    const u8 *r = (const u8 *)BUF;
    static const u8 report = 0x07, state = 0x05;
    for (int i = 0; i < 20; i++) {
        int e = xfer(UIC_CS, &report, 1, BUF, 128);
        spin(600000);     /* also space the two UIC commands */
        if (e || r[127] != (u8)~r[0]) continue;
        if (!(r[2] & 0x80)) {
            if (!i) continue;  /* allow one more scan for A */
            break;
        }
        /* Leave standby setup and maintenance to stock even with A. */
        if (xfer(UIC_CS, &state, 1, BUF, 1)) break;
        return r[0] == ACTIVE || r[0] == TV;
    }
    return 0;
}

void early_main(void) {
    save();
    boot_kernel(boot_request());
    restore();
}

/* the A path, in the second area (FAR) */
static const u8 fcmd[] = { 0x06, 0xb7, 0xe9 };  /* write enable + enter / exit 4-byte addresses */
FAR static void addr4(int on) {
    xfer(FL_CS, fcmd, 1, 0, 0);
    xfer(FL_CS, &fcmd[on ? 1 : 2], 1, 0, 0);
}
/* 1: a menu and a whole kernel at mhdr / khdr (the kernel's image a sector after its header), checked through BUF first
   (nothing of Nintendo's in RAM touched), then the kernel copied to SYS_RAM */
FAR static int whole_at(u32 mhdr, u32 khdr) {
    const u32 *h = (const u32 *)BUF;
    if (flash(mhdr, BUF, 8) || h[0] != 0x554e4d57u || h[1] < 64) return 0;   /* a menu there ("WMNU"; written last,
                                                       after a write checked read back: whole) */
    if (flash(khdr, BUF, 16) || h[0] != SYS_MAGIC || h[1] < 0x100 || h[1] > SYS_END - SYS_IMG) return 0;
    u32 size = h[1], want = h[2], c = ~0u, img = khdr + 0x1000;
    for (u32 o = 0; o < size; o += 4096) {
        u32 k = size - o < 4096 ? size - o : 4096;
        if (flash(img + o, BUF, k)) return 0;
        c = crc32(c, (const u8 *)BUF, k);
    }
    if (~c != want) return 0;
    if (flash(img, SYS_RAM, size)) for (;;) ;        /* (Nintendo's start already overwritten: power off and on.
                                                       A read that worked just before fails only if the pad is failing) */
    return 1;
}
/* Original LVC bytes in the unused part of the bundle header sector. Check before touching stock RAM. */
#define NFC_START 0x50408u
#define NFC_SIZE  (0x50f4cu - NFC_START)
__attribute__((noinline)) static void restore_nfc(u32 b) {
    const u32 *p = (const u32 *)BUF;
    if (flash(b + 0x100, BUF, NFC_SIZE + 4) || ~crc32(~0u, (const u8 *)(p + 1), NFC_SIZE) != *p) return;
    for (u32 i = 0; i < NFC_SIZE / 4; i++) ((u32 *)NFC_START)[i] = p[i + 1];
    REG(0x40) = 0xe3a000df;                         /* undo the entry branch in RAM too */
    dcache_flush();
}

FAR static void boot_kernel(u32 request) {              /* (the kernel's flash start, kernel/src/flash.c: 4-byte addresses) */
    addr4(1);
    if (!flash(SELECTOR, BUF, 4)) {
        u32 b = (*(const u8 *)BUF == 1 ? 0x00500000u : 0x00100000u) + BUNDLE;
        if (request && (whole_at(b + KB_MENU, b) || whole_at(KMENU_HDR, SYS_HDR))) start_kernel();
        restore_nfc(b);
    }
    addr4(0);                                          /* (no whole kernel: the flash given back as Nintendo expects it) */
}
