/*
 *
 * MC6800 simulator - a second, independent CPU core alongside sim09.c's
 * 6809/6309 one, reachable via the "sim00" monitor command.
 *
 * This is a deliberately separate implementation, not a mode flag bolted
 * onto sim09.c: the 6800 and 6809 have different registers, a different
 * (much smaller) opcode map, and different addressing-mode encodings, so
 * sharing the interpreter would mean threading "if 6800 then ... else
 * ..." through every instruction handler. Keeping them as two files that
 * happen to both read/write the same mem[] array is simpler to get right
 * and simpler to verify than a merged one - and it means sim09.c/asm09.c
 * are untouched by this addition.
 *
 * Scope: the real MC6800 instruction set (all defined opcodes, verified
 * against the standard 197-opcode/256-byte decoding table), operating
 * directly on the shared mem[] array. What is intentionally NOT
 * implemented - SWI, RTI, WAI - mirrors this project's own existing
 * precedent for the 6809 core (see sim09.c's SWI/SWI2/SWI3/RTI/CWAI/SYNC,
 * documented in "help" as known limitations): none of them have a
 * meaningful effect without a real interrupt source or vector table, so
 * they print a message and are otherwise a no-op rather than pretending
 * to do something.
 *
 * Also implements the same family of host-I/O pseudo-ops as sim09.c's
 * 6809 core (prtacc/getacc/break/delay1ms/sensekey/save/load), reusing
 * illegal 6800 opcode slots the same way sim09.c reuses illegal 6809
 * ones. Where a 6809 slot happens to be undefined on the 6800 too
 * (getacc/break/sensekey/save/load), the SAME opcode byte is reused for
 * the same pseudo-op, for memorability. Where it collides with a real
 * 6800 instruction (6809's prtacc=$01 is 6800 NOP; 6809's delay1ms=$0B
 * is 6800 SEV), a different free slot is used instead - see the opcode
 * table below for exact values, and note the register convention for
 * "save" also had to change: the 6809 version spreads filename/start/end
 * across X/Y/U, but the 6800 only has X and A:B (no second or third
 * 16-bit register), so 6800's "save" carries its end address as two
 * bytes embedded right after the opcode instead of in a register - see
 * pseudo00_save() below and "help 6800" for the exact encoding.
 *
 * September 2026.
 */

#include "typedef.h"
#include "mgmon.h"
#include <stdio.h>
#include <unistd.h>

/* From mgmon.c */
void prtmsg(char *s);
void prtchr(char ch);
char getchr(void);
int  sensekey(void);
void term_set_icrnl(int on);
void prtadr(int32 adr);
int  ignblk(void);
int32 getadr(void);

void do_sim00(void);

/*
 * Registers. Deliberately separate storage from sim09.c's accu[]/ix[]/
 * pc/c,v,n,z - a "00" suffix throughout marks everything here as 6800
 * state, never read or written by the 6809 core.
 *
 *   a00, b00    8-bit accumulators (no combined D register on the 6800)
 *   x00         16-bit index register (only one - no Y/U)
 *   sp00        16-bit stack pointer
 *   pc00        16-bit program counter
 *
 * Condition code register, unpacked into individual flags (h00=half
 * carry, i00=interrupt mask, n00=negative, z00=zero, v00=overflow,
 * c00=carry) and packed back into the real 6800 CC byte layout only for
 * display (regs00()) and TAP/TPA - bits 7 and 6 always read as 1.
 */

byte a00, b00;
unint16 x00, sp00, pc00;
int h00, i00, n00, z00, v00, c00;

/* Addressing modes, for the disassembler tables below only - execute
   (step00()) hard-codes the right fetch per opcode directly, since each
   op needs distinct C logic anyway. */
enum { M00_NONE = 0, M00_INH, M00_IMM8, M00_IMM16, M00_DIR, M00_IDX, M00_EXT, M00_REL };

/*
 * Mnemonic and addressing-mode tables, one entry per possible opcode
 * byte, transcribed directly from the standard MC6800 decoding table
 * (verified against a reference derived from Motorola's own documented
 * opcode map). Used only by dis00() below, for the optional
 * instruction-trace line in single-step mode ("mode i").  "" / M00_NONE
 * marks a byte with no defined instruction.
 */

static const char *mnem00[256] = {
/* $00 */ "",     "nop",  "getacc","prtacc","delay1ms","break","tap","tpa",
/* $08 */ "inx",  "dex",  "clv",  "sev",  "clc",  "sec",  "cli",  "sei",
/* $10 */ "sba",  "cba",  "",     "",     "load","save","tab","tba",
/* $18 */ "sensekey", "daa",  "",     "aba",  "",     "",     "",     "",
/* $20 */ "bra",  "",     "bhi",  "bls",  "bcc",  "bcs",  "bne",  "beq",
/* $28 */ "bvc",  "bvs",  "bpl",  "bmi",  "bge",  "blt",  "bgt",  "ble",
/* $30 */ "tsx",  "ins",  "pula", "pulb", "des",  "txs",  "psha", "pshb",
/* $38 */ "",     "rts",  "",     "rti",  "",     "",     "wai",  "swi",
/* $40 */ "nega", "",     "",     "coma", "lsra", "",     "rora", "asra",
/* $48 */ "asla", "rola", "deca", "",     "inca", "tsta", "",     "clra",
/* $50 */ "negb", "",     "",     "comb", "lsrb", "",     "rorb", "asrb",
/* $58 */ "aslb", "rolb", "decb", "",     "incb", "tstb", "",     "clrb",
/* $60 */ "neg",  "",     "",     "com",  "lsr",  "",     "ror",  "asr",
/* $68 */ "asl",  "rol",  "dec",  "",     "inc",  "tst",  "jmp",  "clr",
/* $70 */ "neg",  "",     "",     "com",  "lsr",  "",     "ror",  "asr",
/* $78 */ "asl",  "rol",  "dec",  "",     "inc",  "tst",  "jmp",  "clr",
/* $80 */ "suba", "cmpa", "sbca", "",     "anda", "bita", "ldaa", "",
/* $88 */ "eora", "adca", "oraa", "adda", "cpx",  "bsr",  "lds",  "",
/* $90 */ "suba", "cmpa", "sbca", "",     "anda", "bita", "ldaa", "staa",
/* $98 */ "eora", "adca", "oraa", "adda", "cpx",  "",     "lds",  "sts",
/* $A0 */ "suba", "cmpa", "sbca", "",     "anda", "bita", "ldaa", "staa",
/* $A8 */ "eora", "adca", "oraa", "adda", "cpx",  "jsr",  "lds",  "sts",
/* $B0 */ "suba", "cmpa", "sbca", "",     "anda", "bita", "ldaa", "staa",
/* $B8 */ "eora", "adca", "oraa", "adda", "cpx",  "jsr",  "lds",  "sts",
/* $C0 */ "subb", "cmpb", "sbcb", "",     "andb", "bitb", "ldab", "",
/* $C8 */ "eorb", "adcb", "orab", "addb", "",     "",     "ldx",  "",
/* $D0 */ "subb", "cmpb", "sbcb", "",     "andb", "bitb", "ldab", "stab",
/* $D8 */ "eorb", "adcb", "orab", "addb", "",     "",     "ldx",  "stx",
/* $E0 */ "subb", "cmpb", "sbcb", "",     "andb", "bitb", "ldab", "stab",
/* $E8 */ "eorb", "adcb", "orab", "addb", "",     "",     "ldx",  "stx",
/* $F0 */ "subb", "cmpb", "sbcb", "",     "andb", "bitb", "ldab", "stab",
/* $F8 */ "eorb", "adcb", "orab", "addb", "",     "",     "ldx",  "stx"
};

static const byte mode00[256] = {
/* $00 */ M00_NONE, M00_INH, M00_INH,  M00_INH,  M00_INH,  M00_INH,  M00_INH, M00_INH,
/* $08 */ M00_INH,  M00_INH, M00_INH,  M00_INH,  M00_INH,  M00_INH,  M00_INH, M00_INH,
/* $10 */ M00_INH,  M00_INH, M00_NONE, M00_NONE, M00_INH,  M00_EXT,  M00_INH, M00_INH,
/* $18 */ M00_INH,  M00_INH, M00_NONE, M00_INH,  M00_NONE, M00_NONE, M00_NONE, M00_NONE,
/* $20 */ M00_REL,  M00_NONE, M00_REL, M00_REL,  M00_REL,  M00_REL,  M00_REL, M00_REL,
/* $28 */ M00_REL,  M00_REL, M00_REL,  M00_REL,  M00_REL,  M00_REL,  M00_REL, M00_REL,
/* $30 */ M00_INH,  M00_INH, M00_INH,  M00_INH,  M00_INH,  M00_INH,  M00_INH, M00_INH,
/* $38 */ M00_NONE, M00_INH, M00_NONE, M00_INH,  M00_NONE, M00_NONE, M00_INH, M00_INH,
/* $40 */ M00_INH,  M00_NONE, M00_NONE, M00_INH, M00_INH,  M00_NONE, M00_INH, M00_INH,
/* $48 */ M00_INH,  M00_INH, M00_INH,  M00_NONE, M00_INH,  M00_INH,  M00_NONE, M00_INH,
/* $50 */ M00_INH,  M00_NONE, M00_NONE, M00_INH, M00_INH,  M00_NONE, M00_INH, M00_INH,
/* $58 */ M00_INH,  M00_INH, M00_INH,  M00_NONE, M00_INH,  M00_INH,  M00_NONE, M00_INH,
/* $60 */ M00_IDX,  M00_NONE, M00_NONE, M00_IDX, M00_IDX,  M00_NONE, M00_IDX, M00_IDX,
/* $68 */ M00_IDX,  M00_IDX, M00_IDX,  M00_NONE, M00_IDX,  M00_IDX,  M00_IDX, M00_IDX,
/* $70 */ M00_EXT,  M00_NONE, M00_NONE, M00_EXT, M00_EXT,  M00_NONE, M00_EXT, M00_EXT,
/* $78 */ M00_EXT,  M00_EXT, M00_EXT,  M00_NONE, M00_EXT,  M00_EXT,  M00_EXT, M00_EXT,
/* $80 */ M00_IMM8, M00_IMM8, M00_IMM8, M00_NONE, M00_IMM8, M00_IMM8, M00_IMM8, M00_NONE,
/* $88 */ M00_IMM8, M00_IMM8, M00_IMM8, M00_IMM8, M00_IMM16, M00_REL, M00_IMM16, M00_NONE,
/* $90 */ M00_DIR,  M00_DIR, M00_DIR,  M00_NONE, M00_DIR,  M00_DIR,  M00_DIR, M00_DIR,
/* $98 */ M00_DIR,  M00_DIR, M00_DIR,  M00_DIR,  M00_DIR,  M00_NONE, M00_DIR, M00_DIR,
/* $A0 */ M00_IDX,  M00_IDX, M00_IDX,  M00_NONE, M00_IDX,  M00_IDX,  M00_IDX, M00_IDX,
/* $A8 */ M00_IDX,  M00_IDX, M00_IDX,  M00_IDX,  M00_IDX,  M00_IDX,  M00_IDX, M00_IDX,
/* $B0 */ M00_EXT,  M00_EXT, M00_EXT,  M00_NONE, M00_EXT,  M00_EXT,  M00_EXT, M00_EXT,
/* $B8 */ M00_EXT,  M00_EXT, M00_EXT,  M00_EXT,  M00_EXT,  M00_EXT,  M00_EXT, M00_EXT,
/* $C0 */ M00_IMM8, M00_IMM8, M00_IMM8, M00_NONE, M00_IMM8, M00_IMM8, M00_IMM8, M00_NONE,
/* $C8 */ M00_IMM8, M00_IMM8, M00_IMM8, M00_IMM8, M00_NONE, M00_NONE, M00_IMM16, M00_NONE,
/* $D0 */ M00_DIR,  M00_DIR, M00_DIR,  M00_NONE, M00_DIR,  M00_DIR,  M00_DIR, M00_DIR,
/* $D8 */ M00_DIR,  M00_DIR, M00_DIR,  M00_DIR,  M00_NONE, M00_NONE, M00_DIR, M00_DIR,
/* $E0 */ M00_IDX,  M00_IDX, M00_IDX,  M00_NONE, M00_IDX,  M00_IDX,  M00_IDX, M00_IDX,
/* $E8 */ M00_IDX,  M00_IDX, M00_IDX,  M00_IDX,  M00_NONE, M00_NONE, M00_IDX, M00_IDX,
/* $F0 */ M00_EXT,  M00_EXT, M00_EXT,  M00_NONE, M00_EXT,  M00_EXT,  M00_EXT, M00_EXT,
/* $F8 */ M00_EXT,  M00_EXT, M00_EXT,  M00_EXT,  M00_NONE, M00_NONE, M00_EXT, M00_EXT
};

/* ------------------------------------------------------------------ */
/* Fetch / addressing-mode helpers (execute side).                    */
/* ------------------------------------------------------------------ */

static byte fetch8(void)
{
    return mem[pc00++];
}

static unint16 rd16(unint16 a)
{
    return (unint16)((mem[a] << 8) | mem[(unint16)(a + 1)]);
}

static void wr16(unint16 a, unint16 v)
{
    mem[a] = (byte)((v >> 8) & 0xFF);
    mem[(unint16)(a + 1)] = (byte)(v & 0xFF);
}

static unint16 fetch16(void)
{
    unint16 v = rd16(pc00);
    pc00 = (unint16)(pc00 + 2);
    return v;
}

static unint16 addr_dir(void)
{
    return (unint16)fetch8();
}

static unint16 addr_idx(void)
{
    return (unint16)(x00 + fetch8());
}

static unint16 addr_ext(void)
{
    return fetch16();
}

/* ------------------------------------------------------------------ */
/* ALU / shift / rotate effect helpers, shared by the accumulator-     */
/* direct and memory-operand opcode rows (called with &a00/&b00 or     */
/* &mem[ea] respectively - a plain byte pointer either way).           */
/* ------------------------------------------------------------------ */

static void op_neg(byte *v)
{
    v00 = (*v == 0x80);
    c00 = (*v != 0);
    *v = (byte)(-(int)*v);
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
}

static void op_com(byte *v)
{
    *v = (byte)~(*v);
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
    v00 = 0;
    c00 = 1;
}

static void op_lsr(byte *v)
{
    c00 = (*v & 1);
    *v = (byte)(*v >> 1);
    n00 = 0;
    z00 = (*v == 0);
    v00 = n00 ^ c00;
}

static void op_ror(byte *v)
{
    int cin = c00;
    c00 = (*v & 1);
    *v = (byte)((*v >> 1) | (cin ? 0x80 : 0));
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
    v00 = n00 ^ c00;
}

static void op_asr(byte *v)
{
    c00 = (*v & 1);
    *v = (byte)((*v >> 1) | (*v & 0x80));
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
    v00 = n00 ^ c00;
}

static void op_asl(byte *v)
{
    c00 = (*v >= 0x80);
    *v = (byte)(*v << 1);
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
    v00 = n00 ^ c00;
}

static void op_rol(byte *v)
{
    int cin = c00;
    c00 = (*v >= 0x80);
    *v = (byte)((*v << 1) | (cin ? 1 : 0));
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
    v00 = n00 ^ c00;
}

static void op_dec(byte *v)
{
    v00 = (*v == 0x80);
    (*v)--;
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
}

static void op_inc(byte *v)
{
    v00 = (*v == 0x7F);
    (*v)++;
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
}

static void op_tst(byte *v)
{
    n00 = (*v >= 0x80);
    z00 = (*v == 0);
    v00 = 0;
    c00 = 0;
}

static void op_clr(byte *v)
{
    *v = 0;
    n00 = 0;
    z00 = 1;
    v00 = 0;
    c00 = 0;
}

/* Two-operand ALU ops: accumulator (by reference, mutated in place for
   the arithmetic/logic ones) against a fetched memory/immediate byte. */

static void op_suba(byte *acc, byte m)
{
    int wr = (int)*acc - (int)m;
    v00 = ((*acc ^ m ^ wr ^ (wr >> 1)) >> 7) & 1;
    c00 = (*acc < m);
    *acc = (byte)wr;
    n00 = (*acc >= 0x80);
    z00 = (*acc == 0);
}

static void op_cmp(byte acc, byte m)
{
    int wr = (int)acc - (int)m;
    v00 = ((acc ^ m ^ wr ^ (wr >> 1)) >> 7) & 1;
    c00 = (acc < m);
    n00 = (((byte)wr) >= 0x80);
    z00 = (((byte)wr) == 0);
}

static void op_sbc(byte *acc, byte m)
{
    int cin = c00;
    int wr = (int)*acc - (int)m - cin;
    v00 = ((*acc ^ m ^ wr ^ (wr >> 1)) >> 7) & 1;
    c00 = (*acc < (m + cin));
    *acc = (byte)wr;
    n00 = (*acc >= 0x80);
    z00 = (*acc == 0);
}

static void op_and(byte *acc, byte m)
{
    *acc = (byte)(*acc & m);
    n00 = (*acc >= 0x80);
    z00 = (*acc == 0);
    v00 = 0;
}

static void op_bit(byte acc, byte m)
{
    byte r = (byte)(acc & m);
    n00 = (r >= 0x80);
    z00 = (r == 0);
    v00 = 0;
}

static void op_lda(byte *acc, byte m)
{
    *acc = m;
    n00 = (*acc >= 0x80);
    z00 = (*acc == 0);
    v00 = 0;
}

static void op_eor(byte *acc, byte m)
{
    *acc = (byte)(*acc ^ m);
    n00 = (*acc >= 0x80);
    z00 = (*acc == 0);
    v00 = 0;
}

/* ADC/ADD (and ABA, which reuses this) are the only 6800 ops that touch
   H - carry out of bit 3 - matching real hardware and this project's own
   H handling for the 6809's ADDA/ADCA in sim09.c. */

static void op_adc(byte *acc, byte m)
{
    int cin = c00;
    int wr = (int)*acc + (int)m + cin;
    v00 = ((*acc ^ m ^ wr ^ (wr >> 1)) >> 7) & 1;
    h00 = ((*acc ^ m ^ wr) & 0x10) != 0;
    c00 = (wr > 0xFF);
    *acc = (byte)wr;
    n00 = (*acc >= 0x80);
    z00 = (*acc == 0);
}

static void op_ora(byte *acc, byte m)
{
    *acc = (byte)(*acc | m);
    n00 = (*acc >= 0x80);
    z00 = (*acc == 0);
    v00 = 0;
}

static void op_add(byte *acc, byte m)
{
    int wr = (int)*acc + (int)m;
    v00 = ((*acc ^ m ^ wr ^ (wr >> 1)) >> 7) & 1;
    h00 = ((*acc ^ m ^ wr) & 0x10) != 0;
    c00 = (wr > 0xFF);
    *acc = (byte)wr;
    n00 = (*acc >= 0x80);
    z00 = (*acc == 0);
}

static void op_cpx(unint16 m)
{
    int wr = (int)x00 - (int)m;
    v00 = ((x00 ^ m ^ wr ^ (wr >> 1)) >> 15) & 1;
    n00 = (((unint16)wr) >= 0x8000);
    z00 = (((unint16)wr) == 0);
    /* C is not affected by CPX, per the documented 6800 flag table. */
}

static void op_ld16(unint16 *reg, unint16 m)
{
    *reg = m;
    n00 = (*reg >= 0x8000);
    z00 = (*reg == 0);
    v00 = 0;
}

static void op_st16_flags(unint16 v)
{
    n00 = (v >= 0x8000);
    z00 = (v == 0);
    v00 = 0;
}

/* DAA - decimal-adjust A after ADDA/ADCA/ABA. Same algorithm shape as
   sim09.c's 6809 DAA (the 6809's version is itself descended from the
   6800's), reimplemented fresh here rather than shared, since sim00.c
   must not call into sim09.c. V after DAA is documented as undefined on
   real 6800 hardware; clearing it is a reasonable, disclosed choice
   rather than a guess at unspecified behavior. */

static void op_daa(void)
{
    int msn = a00 & 0xF0;
    int lsn = a00 & 0x0F;
    int cf = 0;
    int t;

    if (lsn > 9 || h00)
        cf |= 0x06;
    if (msn > 0x80 && lsn > 9)
        cf |= 0x60;
    if (msn > 0x90 || c00)
        cf |= 0x60;

    t = a00 + cf;
    a00 = (byte)t;
    c00 = c00 || (t > 0xFF);
    n00 = (a00 >= 0x80);
    z00 = (a00 == 0);
    v00 = 0;
}

static byte pack_cc(void)
{
    return (byte)(0xC0 | (h00 << 5) | (i00 << 4) | (n00 << 3) | (z00 << 2) | (v00 << 1) | c00);
}

/* ------------------------------------------------------------------ */
/* Host-I/O pseudo-ops - see the file header comment for which opcode  */
/* each one lives at and why, and how "save" differs from the 6809     */
/* version (register-starved 6800 needs one inline operand it doesn't  */
/* need on the 6809). Own adm3a_state00/adm3a_row00, reset each time   */
/* do_sim00() is entered below - deliberately not shared with sim09.c's */
/* private adm3a_state/adm3a_row, even though both end up calling the  */
/* same adm3a_putc() utility (that function is explicitly designed for */
/* multiple independent callers - see its comment in mgmon.h).         */
/* ------------------------------------------------------------------ */

static int adm3a_state00;
static int adm3a_row00;
static int pending_console_key00;

#define PSEUDO00_FNAME_MAX 32

static int pseudo00_getfname(char *buf)
{
    int i;
    unint16 a = x00;

    for (i = 0; i < PSEUDO00_FNAME_MAX - 1 && mem[a] >= 0x21; i++, a++)
        buf[i] = (char)mem[a];
    buf[i] = '\0';
    return i;
}

/* save ($15): X=filename, A:B=start address (inclusive). Unlike the
   6809 version, the end address can't come from a third register (the
   6800 only has X and A:B) - it is instead two bytes embedded directly
   after the opcode, exactly like an extended-addressing operand, and
   step00() below always consumes them via fetch16() before calling
   this, so pc00 stays correctly synced even on an error path. */

static void pseudo00_save(unint16 end)
{
    char fname[PSEUDO00_FNAME_MAX];
    FILE *f;
    unint16 start;
    unint32 len, i;

    if (pseudo00_getfname(fname) == 0)
    {
        prtmsg("save: empty filename\n");
        return;
    }
    start = (unint16)(((unint16)a00 << 8) | b00);
    f = fopen(fname, "wb");
    if (f == NULL)
    {
        prtmsg("save: can't create ");
        prtmsg(fname);
        prtmsg("\n");
        return;
    }
    len = (end >= start) ? ((unint32)end - start + 1) : 0;
    for (i = 0; i < len; i++)
        fputc(mem[(unint16)(start + i)], f);
    fclose(f);
}

/* load ($14): X=filename, A:B=start address. Reads the whole file into
   memory from there, then leaves A:B pointing at the last byte written
   (unchanged if the file was empty) - the 6809 version does the same
   with Y instead of A:B, again just following what registers the 6800
   actually has. */

static void pseudo00_load(void)
{
    char fname[PSEUDO00_FNAME_MAX];
    FILE *f;
    int ch, got;
    unint16 a;

    if (pseudo00_getfname(fname) == 0)
    {
        prtmsg("load: empty filename\n");
        return;
    }
    f = fopen(fname, "rb");
    if (f == NULL)
    {
        prtmsg("load: can't open ");
        prtmsg(fname);
        prtmsg("\n");
        return;
    }
    a = (unint16)(((unint16)a00 << 8) | b00);
    got = 0;
    while ((ch = fgetc(f)) != EOF)
    {
        mem[a] = (byte)ch;
        got = 1;
        a++;
    }
    fclose(f);
    if (got)
    {
        a--;
        a00 = (byte)(a >> 8);
        b00 = (byte)(a & 0xFF);
    }
}

/* ------------------------------------------------------------------ */
/* Instruction dispatch. Returns 1 when the "break" pseudo-op fires    */
/* (do_sim00() below should stop the run loop), 0 otherwise.           */
/* ------------------------------------------------------------------ */

static int step00(byte op)
{
    switch (op)
    {
        /* $00-$1F: inherent misc */
        case 0x02: a00 = (byte)(pending_console_key00 ? pending_console_key00 : getchr());
                   pending_console_key00 = 0;
                   break;                                      /* getacc */
        case 0x03: adm3a_putc(&adm3a_state00, &adm3a_row00, (unsigned char)a00); break; /* prtacc */
        case 0x04: usleep(1000); break;                        /* delay1ms */
        case 0x05: return 1;                                   /* break: stop the running program */
        case 0x14: pseudo00_load(); break;                     /* load */
        case 0x15: { unint16 end = fetch16(); pseudo00_save(end); } break; /* save */
        case 0x18: a00 = (byte)(pending_console_key00 ? pending_console_key00 : sensekey());
                   pending_console_key00 = 0;
                   break;                                      /* sensekey: key code, or 0 if none waiting */
        case 0x01: break;                                  /* nop */
        case 0x06: {                                        /* tap */
            byte v = a00;
            h00 = (v >> 5) & 1; i00 = (v >> 4) & 1; n00 = (v >> 3) & 1;
            z00 = (v >> 2) & 1; v00 = (v >> 1) & 1; c00 = v & 1;
            } break;
        case 0x07: a00 = pack_cc(); break;                  /* tpa */
        case 0x08: x00++; z00 = (x00 == 0); break;          /* inx - only Z affected */
        case 0x09: x00--; z00 = (x00 == 0); break;          /* dex - only Z affected */
        case 0x0A: v00 = 0; break;                          /* clv */
        case 0x0B: v00 = 1; break;                          /* sev */
        case 0x0C: c00 = 0; break;                          /* clc */
        case 0x0D: c00 = 1; break;                          /* sec */
        case 0x0E: i00 = 0; break;                          /* cli */
        case 0x0F: i00 = 1; break;                          /* sei */
        case 0x10: op_suba(&a00, b00); break;                /* sba: a = a-b */
        case 0x11: op_cmp(a00, b00); break;                  /* cba */
        case 0x16: b00 = a00; n00 = (b00 >= 0x80); z00 = (b00 == 0); v00 = 0; break; /* tab */
        case 0x17: a00 = b00; n00 = (a00 >= 0x80); z00 = (a00 == 0); v00 = 0; break; /* tba */
        case 0x19: op_daa(); break;
        case 0x1B: op_add(&a00, b00); break;                 /* aba: a = a+b */

        /* $20-$2F: relative branches */
        case 0x20: { int r = (int)(signed char)fetch8(); pc00 = (unint16)(pc00 + r); } break; /* bra */
        case 0x22: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (!c00 && !z00) pc00 = t; } break; /* bhi */
        case 0x23: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (c00 || z00) pc00 = t; } break; /* bls */
        case 0x24: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (!c00) pc00 = t; } break; /* bcc */
        case 0x25: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (c00) pc00 = t; } break; /* bcs */
        case 0x26: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (!z00) pc00 = t; } break; /* bne */
        case 0x27: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (z00) pc00 = t; } break; /* beq */
        case 0x28: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (!v00) pc00 = t; } break; /* bvc */
        case 0x29: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (v00) pc00 = t; } break; /* bvs */
        case 0x2A: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (!n00) pc00 = t; } break; /* bpl */
        case 0x2B: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (n00) pc00 = t; } break; /* bmi */
        case 0x2C: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (!(n00 ^ v00)) pc00 = t; } break; /* bge */
        case 0x2D: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (n00 ^ v00) pc00 = t; } break; /* blt */
        case 0x2E: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (!(z00 || (n00 ^ v00))) pc00 = t; } break; /* bgt */
        case 0x2F: { int r = (int)(signed char)fetch8(); unint16 t = (unint16)(pc00 + r); if (z00 || (n00 ^ v00)) pc00 = t; } break; /* ble */

        /* $30-$3F: inherent stack/misc */
        case 0x30: x00 = (unint16)(sp00 + 1); break;         /* tsx - documented 6800 quirk: X = SP+1 */
        case 0x31: sp00++; break;                             /* ins */
        case 0x32: a00 = mem[++sp00]; break;                  /* pula - increment SP, then load */
        case 0x33: b00 = mem[++sp00]; break;                  /* pulb - increment SP, then load */
        case 0x34: sp00--; break;                             /* des */
        case 0x35: sp00 = (unint16)(x00 - 1); break;          /* txs - inverse of tsx's quirk */
        case 0x36: mem[sp00--] = a00; break;                  /* psha - store, then decrement SP */
        case 0x37: mem[sp00--] = b00; break;                  /* pshb - store, then decrement SP */
        case 0x39: {                                          /* rts */
            unint16 h = mem[++sp00];
            unint16 l = mem[++sp00];
            pc00 = (unint16)((h << 8) | l);
            } break;
        case 0x3B: prtmsg("RTI not implemented\n"); break;
        case 0x3E: prtmsg("WAI not implemented\n"); break;
        case 0x3F: prtmsg("SWI not implemented\n"); break;

        /* $40-$4F: accumulator A, inherent single-operand */
        case 0x40: op_neg(&a00); break;
        case 0x43: op_com(&a00); break;
        case 0x44: op_lsr(&a00); break;
        case 0x46: op_ror(&a00); break;
        case 0x47: op_asr(&a00); break;
        case 0x48: op_asl(&a00); break;
        case 0x49: op_rol(&a00); break;
        case 0x4A: op_dec(&a00); break;
        case 0x4C: op_inc(&a00); break;
        case 0x4D: op_tst(&a00); break;
        case 0x4F: op_clr(&a00); break;

        /* $50-$5F: accumulator B, same ops */
        case 0x50: op_neg(&b00); break;
        case 0x53: op_com(&b00); break;
        case 0x54: op_lsr(&b00); break;
        case 0x56: op_ror(&b00); break;
        case 0x57: op_asr(&b00); break;
        case 0x58: op_asl(&b00); break;
        case 0x59: op_rol(&b00); break;
        case 0x5A: op_dec(&b00); break;
        case 0x5C: op_inc(&b00); break;
        case 0x5D: op_tst(&b00); break;
        case 0x5F: op_clr(&b00); break;

        /* $60-$6F: same ops, indexed memory operand */
        case 0x60: op_neg(&mem[addr_idx()]); break;
        case 0x63: op_com(&mem[addr_idx()]); break;
        case 0x64: op_lsr(&mem[addr_idx()]); break;
        case 0x66: op_ror(&mem[addr_idx()]); break;
        case 0x67: op_asr(&mem[addr_idx()]); break;
        case 0x68: op_asl(&mem[addr_idx()]); break;
        case 0x69: op_rol(&mem[addr_idx()]); break;
        case 0x6A: op_dec(&mem[addr_idx()]); break;
        case 0x6C: op_inc(&mem[addr_idx()]); break;
        case 0x6D: op_tst(&mem[addr_idx()]); break;
        case 0x6E: pc00 = addr_idx(); break;                  /* jmp */
        case 0x6F: op_clr(&mem[addr_idx()]); break;

        /* $70-$7F: same ops, extended memory operand */
        case 0x70: op_neg(&mem[addr_ext()]); break;
        case 0x73: op_com(&mem[addr_ext()]); break;
        case 0x74: op_lsr(&mem[addr_ext()]); break;
        case 0x76: op_ror(&mem[addr_ext()]); break;
        case 0x77: op_asr(&mem[addr_ext()]); break;
        case 0x78: op_asl(&mem[addr_ext()]); break;
        case 0x79: op_rol(&mem[addr_ext()]); break;
        case 0x7A: op_dec(&mem[addr_ext()]); break;
        case 0x7C: op_inc(&mem[addr_ext()]); break;
        case 0x7D: op_tst(&mem[addr_ext()]); break;
        case 0x7E: pc00 = addr_ext(); break;                  /* jmp */
        case 0x7F: op_clr(&mem[addr_ext()]); break;

        /* $80-$8F: accumulator A, immediate (+ CPX/BSR/LDS, all 16-bit
           or relative rather than following the 8-bit-immediate pattern) */
        case 0x80: op_suba(&a00, fetch8()); break;
        case 0x81: op_cmp(a00, fetch8()); break;
        case 0x82: op_sbc(&a00, fetch8()); break;
        case 0x84: op_and(&a00, fetch8()); break;
        case 0x85: op_bit(a00, fetch8()); break;
        case 0x86: op_lda(&a00, fetch8()); break;
        case 0x88: op_eor(&a00, fetch8()); break;
        case 0x89: op_adc(&a00, fetch8()); break;
        case 0x8A: op_ora(&a00, fetch8()); break;
        case 0x8B: op_add(&a00, fetch8()); break;
        case 0x8C: op_cpx(fetch16()); break;
        case 0x8D: {                                          /* bsr */
            int r = (int)(signed char)fetch8();
            unint16 ret = pc00;
            mem[sp00--] = ret & 0xFF;          /* PC(LO) at SP, then decrement */
            mem[sp00--] = (ret >> 8) & 0xFF;   /* PC(HI) at SP-1, then decrement */
            pc00 = (unint16)(pc00 + r);
            } break;
        case 0x8E: op_ld16(&sp00, fetch16()); break;          /* lds */

        /* $90-$9F: accumulator A, direct (+ CPX/LDS/STS direct) */
        case 0x90: op_suba(&a00, mem[addr_dir()]); break;
        case 0x91: op_cmp(a00, mem[addr_dir()]); break;
        case 0x92: op_sbc(&a00, mem[addr_dir()]); break;
        case 0x94: op_and(&a00, mem[addr_dir()]); break;
        case 0x95: op_bit(a00, mem[addr_dir()]); break;
        case 0x96: op_lda(&a00, mem[addr_dir()]); break;
        case 0x97: { unint16 ea = addr_dir(); mem[ea] = a00; n00 = (a00 >= 0x80); z00 = (a00 == 0); v00 = 0; } break; /* staa */
        case 0x98: op_eor(&a00, mem[addr_dir()]); break;
        case 0x99: op_adc(&a00, mem[addr_dir()]); break;
        case 0x9A: op_ora(&a00, mem[addr_dir()]); break;
        case 0x9B: op_add(&a00, mem[addr_dir()]); break;
        case 0x9C: op_cpx(rd16(addr_dir())); break;
        case 0x9E: op_ld16(&sp00, rd16(addr_dir())); break;   /* lds */
        case 0x9F: { unint16 ea = addr_dir(); wr16(ea, sp00); op_st16_flags(sp00); } break; /* sts */

        /* $A0-$AF: accumulator A, indexed (+ CPX/JSR/LDS/STS indexed) */
        case 0xA0: op_suba(&a00, mem[addr_idx()]); break;
        case 0xA1: op_cmp(a00, mem[addr_idx()]); break;
        case 0xA2: op_sbc(&a00, mem[addr_idx()]); break;
        case 0xA4: op_and(&a00, mem[addr_idx()]); break;
        case 0xA5: op_bit(a00, mem[addr_idx()]); break;
        case 0xA6: op_lda(&a00, mem[addr_idx()]); break;
        case 0xA7: { unint16 ea = addr_idx(); mem[ea] = a00; n00 = (a00 >= 0x80); z00 = (a00 == 0); v00 = 0; } break; /* staa */
        case 0xA8: op_eor(&a00, mem[addr_idx()]); break;
        case 0xA9: op_adc(&a00, mem[addr_idx()]); break;
        case 0xAA: op_ora(&a00, mem[addr_idx()]); break;
        case 0xAB: op_add(&a00, mem[addr_idx()]); break;
        case 0xAC: op_cpx(rd16(addr_idx())); break;
        case 0xAD: {                                          /* jsr, indexed */
            unint16 ea = addr_idx();
            unint16 ret = pc00;
            mem[sp00--] = ret & 0xFF;          /* PC(LO) at SP, then decrement */
            mem[sp00--] = (ret >> 8) & 0xFF;   /* PC(HI) at SP-1, then decrement */
            pc00 = ea;
            } break;
        case 0xAE: op_ld16(&sp00, rd16(addr_idx())); break;   /* lds */
        case 0xAF: { unint16 ea = addr_idx(); wr16(ea, sp00); op_st16_flags(sp00); } break; /* sts */

        /* $B0-$BF: accumulator A, extended (+ CPX/JSR/LDS/STS extended) */
        case 0xB0: op_suba(&a00, mem[addr_ext()]); break;
        case 0xB1: op_cmp(a00, mem[addr_ext()]); break;
        case 0xB2: op_sbc(&a00, mem[addr_ext()]); break;
        case 0xB4: op_and(&a00, mem[addr_ext()]); break;
        case 0xB5: op_bit(a00, mem[addr_ext()]); break;
        case 0xB6: op_lda(&a00, mem[addr_ext()]); break;
        case 0xB7: { unint16 ea = addr_ext(); mem[ea] = a00; n00 = (a00 >= 0x80); z00 = (a00 == 0); v00 = 0; } break; /* staa */
        case 0xB8: op_eor(&a00, mem[addr_ext()]); break;
        case 0xB9: op_adc(&a00, mem[addr_ext()]); break;
        case 0xBA: op_ora(&a00, mem[addr_ext()]); break;
        case 0xBB: op_add(&a00, mem[addr_ext()]); break;
        case 0xBC: op_cpx(rd16(addr_ext())); break;
        case 0xBD: {                                          /* jsr, extended */
            unint16 ea = addr_ext();
            unint16 ret = pc00;
            mem[sp00--] = ret & 0xFF;          /* PC(LO) at SP, then decrement */
            mem[sp00--] = (ret >> 8) & 0xFF;   /* PC(HI) at SP-1, then decrement */
            pc00 = ea;
            } break;
        case 0xBE: op_ld16(&sp00, rd16(addr_ext())); break;   /* lds */
        case 0xBF: { unint16 ea = addr_ext(); wr16(ea, sp00); op_st16_flags(sp00); } break; /* sts */

        /* $C0-$CF: accumulator B, immediate (+ LDX immediate) */
        case 0xC0: op_suba(&b00, fetch8()); break;
        case 0xC1: op_cmp(b00, fetch8()); break;
        case 0xC2: op_sbc(&b00, fetch8()); break;
        case 0xC4: op_and(&b00, fetch8()); break;
        case 0xC5: op_bit(b00, fetch8()); break;
        case 0xC6: op_lda(&b00, fetch8()); break;
        case 0xC8: op_eor(&b00, fetch8()); break;
        case 0xC9: op_adc(&b00, fetch8()); break;
        case 0xCA: op_ora(&b00, fetch8()); break;
        case 0xCB: op_add(&b00, fetch8()); break;
        case 0xCE: op_ld16(&x00, fetch16()); break;           /* ldx */

        /* $D0-$DF: accumulator B, direct (+ LDX/STX direct) */
        case 0xD0: op_suba(&b00, mem[addr_dir()]); break;
        case 0xD1: op_cmp(b00, mem[addr_dir()]); break;
        case 0xD2: op_sbc(&b00, mem[addr_dir()]); break;
        case 0xD4: op_and(&b00, mem[addr_dir()]); break;
        case 0xD5: op_bit(b00, mem[addr_dir()]); break;
        case 0xD6: op_lda(&b00, mem[addr_dir()]); break;
        case 0xD7: { unint16 ea = addr_dir(); mem[ea] = b00; n00 = (b00 >= 0x80); z00 = (b00 == 0); v00 = 0; } break; /* stab */
        case 0xD8: op_eor(&b00, mem[addr_dir()]); break;
        case 0xD9: op_adc(&b00, mem[addr_dir()]); break;
        case 0xDA: op_ora(&b00, mem[addr_dir()]); break;
        case 0xDB: op_add(&b00, mem[addr_dir()]); break;
        case 0xDE: op_ld16(&x00, rd16(addr_dir())); break;    /* ldx */
        case 0xDF: { unint16 ea = addr_dir(); wr16(ea, x00); op_st16_flags(x00); } break; /* stx */

        /* $E0-$EF: accumulator B, indexed (+ LDX/STX indexed) */
        case 0xE0: op_suba(&b00, mem[addr_idx()]); break;
        case 0xE1: op_cmp(b00, mem[addr_idx()]); break;
        case 0xE2: op_sbc(&b00, mem[addr_idx()]); break;
        case 0xE4: op_and(&b00, mem[addr_idx()]); break;
        case 0xE5: op_bit(b00, mem[addr_idx()]); break;
        case 0xE6: op_lda(&b00, mem[addr_idx()]); break;
        case 0xE7: { unint16 ea = addr_idx(); mem[ea] = b00; n00 = (b00 >= 0x80); z00 = (b00 == 0); v00 = 0; } break; /* stab */
        case 0xE8: op_eor(&b00, mem[addr_idx()]); break;
        case 0xE9: op_adc(&b00, mem[addr_idx()]); break;
        case 0xEA: op_ora(&b00, mem[addr_idx()]); break;
        case 0xEB: op_add(&b00, mem[addr_idx()]); break;
        case 0xEE: op_ld16(&x00, rd16(addr_idx())); break;    /* ldx */
        case 0xEF: { unint16 ea = addr_idx(); wr16(ea, x00); op_st16_flags(x00); } break; /* stx */

        /* $F0-$FF: accumulator B, extended (+ LDX/STX extended) */
        case 0xF0: op_suba(&b00, mem[addr_ext()]); break;
        case 0xF1: op_cmp(b00, mem[addr_ext()]); break;
        case 0xF2: op_sbc(&b00, mem[addr_ext()]); break;
        case 0xF4: op_and(&b00, mem[addr_ext()]); break;
        case 0xF5: op_bit(b00, mem[addr_ext()]); break;
        case 0xF6: op_lda(&b00, mem[addr_ext()]); break;
        case 0xF7: { unint16 ea = addr_ext(); mem[ea] = b00; n00 = (b00 >= 0x80); z00 = (b00 == 0); v00 = 0; } break; /* stab */
        case 0xF8: op_eor(&b00, mem[addr_ext()]); break;
        case 0xF9: op_adc(&b00, mem[addr_ext()]); break;
        case 0xFA: op_ora(&b00, mem[addr_ext()]); break;
        case 0xFB: op_add(&b00, mem[addr_ext()]); break;
        case 0xFE: op_ld16(&x00, rd16(addr_ext())); break;    /* ldx */
        case 0xFF: { unint16 ea = addr_ext(); wr16(ea, x00); op_st16_flags(x00); } break; /* stx */

        default: prtmsg("Undefined instruction\n"); break;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Trace-mode support: register display and a peek-only disassembler   */
/* (never mutates pc00 - step00() above does its own independent       */
/* fetch when the instruction is actually executed).                   */
/* ------------------------------------------------------------------ */

static void regs00(void)
{
    printf("PC=%04X A=%02X B=%02X X=%04X SP=%04X CC=%02X (H%d I%d N%d Z%d V%d C%d)",
           pc00, a00, b00, x00, sp00, pack_cc(), h00, i00, n00, z00, v00, c00);
    fflush(stdout);
}

static void dis00(unint16 a)
{
    unint16 p = a;
    byte op = mem[p++];
    const char *m = mnem00[op];

    printf("%04X   ", a);
    if (m[0] == 0)
    {
        printf("undef");
        fflush(stdout);
        return;
    }
    printf("%s", m);

    switch (mode00[op])
    {
        case M00_IMM8:  printf(" #$%02X", mem[p]); break;
        case M00_IMM16: printf(" #$%04X", (mem[p] << 8) | mem[p + 1]); break;
        case M00_DIR:   printf(" $%02X", mem[p]); break;
        case M00_IDX:   printf(" $%02X,x", mem[p]); break;
        case M00_EXT:   printf(" $%04X", (mem[p] << 8) | mem[p + 1]); break;
        case M00_REL:   {
            int r = (int)(signed char)mem[p];
            unint16 t = (unint16)(p + 1 + r);
            printf(" $%04X", t);
            } break;
        default: break;
    }
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* Entry point - "sim00 [addr]", mirroring "run [addr]" in sim09.c:    */
/* optional start address, mode s/r/i/p/q/g all honored the same way,  */
/* ESC breaks a free-running program.                                  */
/* ------------------------------------------------------------------ */

void do_sim00(void)
{
    long escchk = 0;
    int stop = 0;

    pending_console_key00 = 0;

    if (ignblk() != CR)
    {
        pc00 = (unint16)getadr();
        prtmsg("Running from ");
        prtadr(pc00);
        prtmsg("\n");
    }

    /* Fresh ADM3A parser state each time sim00 is entered, same as
       sim09.c's do_run() does for its own state - see the "prtacc"
       pseudo-op above. */
    adm3a_state00 = ADM3A_NORMAL;
    adm3a_row00 = 0;

    term_set_icrnl(0);

    while (!stop)
    {
        if (mode_s != 0)
        {
            char kc;
            if (mode_r)
                regs00();
            if (mode_i)
            {
                prtmsg("   $");
                dis00(pc00);
                prtmsg("\n");
            }
            else if (mode_r)
                prtmsg("\n");

            kc = getchr();
            if (kc == CR)
                stop = 1;
            else if (kc == 0x1B)
            {
                stop = 1;
                prtmsg("Break (ESC)\n");
            }
        }
        else if (((++escchk) & 0x7F) == 0 && !pending_console_key00)
        {
            int key = sensekey();
            if (key == 0x1B)
            {
                stop = 1;
                prtmsg("Break (ESC)\n");
            }
            else
                pending_console_key00 = key;
        }

        if (!stop)
        {
            byte op = mem[pc00++];
            if (step00(op))
                stop = 1;
        }

        if (mode_p && pc00 == break_pc)
            stop = 1;
        if (mode_q && pc00 == break_qpc)
            stop = 1;
        if (mode_g && break_g-- == 0)
            stop = 1;
    }

    term_set_icrnl(1);
}
