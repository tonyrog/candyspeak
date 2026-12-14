// CandySpeak interactive commands -- the REPL's command layer.
//
// Split out of csp_rt.c because it is the one part with almost no ties back
// into it: the whole block referenced exactly ONE static from the runtime
// (model_state), everything else it needs is already public in csp.h. That
// makes the boundary real rather than a comment. CSP_HAVE_CONSOLE draws it: a
// plain exec node (CSP_EXEC_ONLY) has no commands; a rexec node (CSP_REXEC as
// well) has them all but the compiler -- what it runs comes as an image or as a
// patch the host compiled against it (/patch), never as source.
//
// The file is guarded as a whole rather than per-function: the Arduino build
// compiles every .c in the sketch directory, so leaving an empty translation
// unit is how you opt out there.
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "csp.h"
#include "csp_words.h"   // the words from utils/words.terms
#include "csp_strings.h"   // shared RODATA strings (generated from strings.tab)
#include "csp_parse.h"
#include "csp_compile.h"
#include "csp_print.h"
#include "csp_expr.h"
#include "csp_reply.h"   // /dump and /patch refuse by number
// Firmware upgrade mode. Guarded, not unconditional: csp_flash.c is linked
// everywhere but a flash BACKEND (erase/write/read) is not -- only a part with
// a driver has one. Without the guard /upgrade would be an undefined reference
// on every board that has no way to program itself.
#if defined(CSP_HAVE_FLASH)
#include "csp_flash.h"
#endif

#if defined(CSP_HAVE_CONSOLE)

// ============================================================
// Interactive command handling
// ============================================================

#define MAX_ARGV 32

#if !defined(CSP_REXEC_SLIM)
static int cmd_help(csp_rt_t* st, int argc, char* argv[]);
#if defined(CSP_HAVE_LISTING)
static int cmd_list(csp_rt_t* st, int argc, char* arg[]);
static int cmd_state(csp_rt_t* st, int argc, char* argv[]);
#endif /* CSP_HAVE_LISTING */
#endif /* !CSP_REXEC_SLIM */
#if defined(CSP_HAVE_FLASH)
// What an application slot holds. /images says it in words, /dump info as
// the number.
#define SLOT_ERASED     0
#define SLOT_IMAGE      1
#define SLOT_FOREIGN    2   // something, not an image: a write that did not finish
#define SLOT_BAD_CRC    3
#define SLOT_UNREADABLE 4
#define SLOT_NONE       5   // not an application slot: runtime, store, patch

static int region_image(const csp_device_t* d, const csp_region_t* r,
			csp_image_header_t* fh)
{
    uint32_t off = csp_region_offset(d, r);

    if ((csp_region_size(d, r) < sizeof(*fh)) ||
	(csp_flash_read(off, fh, sizeof(*fh)) != CSP_FLASH_OK))
	return SLOT_UNREADABLE;
    if ((fh->magic[0] == 0xFF) && (fh->magic[1] == 0xFF) &&
	(fh->magic[2] == 0xFF) && (fh->magic[3] == 0xFF))
	return SLOT_ERASED;
    if ((fh->magic[0] != CSP_IMAGE_MAGIC0) || (fh->magic[1] != CSP_IMAGE_MAGIC1) ||
	(fh->magic[2] != CSP_IMAGE_MAGIC2) || (fh->magic[3] != CSP_IMAGE_MAGIC3))
	return SLOT_FOREIGN;
    if (csp_crc16(0xFFFF, fh, sizeof(*fh) - sizeof(uint16_t), 0) != fh->crc_hdr)
	return SLOT_BAD_CRC;
    return SLOT_IMAGE;
}
#endif

#if !defined(CSP_REXEC_SLIM)
// /images -- what this firmware linked in. The registry answers that; it does
// NOT answer what is on the chip (a FAILSAFE flashed on its own, an A/B slot
// updated in the field), which needs a flash scan.
static int cmd_images(csp_rt_t* st, int argc, char* argv[])
{
    int n = csp_image_count();
    int i;
    (void)argc; (void)argv; (void)st;

    for (i = 0; i < n; i++) {
	const uint8_t* base = csp_image_at(i);
	csp_image_header_t h;
	int ok;
	// A slot is numbered whether it holds an image or not; an empty one is
	// said below, by its name.
	if (!csp_image_is(base))
	    continue;
	h = ro_header((const csp_image_header_t*)base);
	ok = (csp_crc16(0xFFFF, &h, sizeof(h) - sizeof(uint16_t), 0) == h.crc_hdr);
	csp_print_uint(i);
	csp_print_lit(": ");
	csp_print_rostr((h.role == CSP_ROLE_FAILSAFE) ? ros_FAILSAFE : ros_ROM);
	csp_print_lit(" gen=");
	csp_print_uint(h.generation);
	csp_print_lit(" size=");
	csp_print_uint(h.size);
	csp_print_lit(" rules=");
	csp_print_uint(h.n_instr);
	// csp_print_line stashes its argument as a static flash literal, so it
	// takes a literal and not an expression.
	if (ok)
	    csp_print_line("");
	else
	    csp_print_line("  (header CRC BAD)");
    }
    if (n == 0)
	csp_print_line("no images registered");
#if defined(CSP_HAVE_FLASH)
    // ...and what is ON THE CHIP, which is a different question and the one an
    // upgrade changes. A slot holds an image, or it is blank, or it holds
    // something that did not finish arriving -- and only the last of those is
    // worth a warning, so they are told apart rather than lumped as "no image".
    {
	const csp_device_t* d = csp_device();
	uint8_t k;
	for (k = 0; (d != NULL) && (k < d->nregion); k++) {
	    const csp_region_t* r = &d->region[k];
	    csp_image_header_t fh;
	    uint32_t off = csp_region_offset(d, r);

	    if (r->kind != CSP_REG_APP)
		continue;
	    (void)off;
	    csp_print_str(r->name);
	    csp_print_lit(": ");
	    switch (region_image(d, r, &fh)) {
	    case SLOT_UNREADABLE: csp_print_line("unreadable"); continue;
	    case SLOT_ERASED:     csp_print_line("erased"); continue;
	    case SLOT_FOREIGN:    csp_print_line("not an image"); continue;
	    case SLOT_BAD_CRC:    csp_print_line("header CRC BAD"); continue;
	    default: break;
	    }
	    csp_print_rostr((fh.role == CSP_ROLE_FAILSAFE)
			    ? ros_FAILSAFE : ros_ROM);
	    csp_print_lit(" gen=");
	    csp_print_uint(fh.generation);
	    csp_print_lit(" size=");
	    csp_print_uint(fh.size);
	    csp_print_lit(" rules=");
	    csp_print_uint(fh.n_instr);
	    csp_print_line("");
	}
    }
#endif
    return CSP_CMD_OK;
}

static int cmd_reset(csp_rt_t* st, int argc, char* argv[]);
static int cmd_clear(csp_rt_t* st, int argc, char* argv[]);
static int cmd_undo(csp_rt_t* st, int argc, char* argv[]);
#endif /* !CSP_REXEC_SLIM */
static int cmd_patch(csp_rt_t* st, int argc, char* argv[]);
#if !defined(CSP_REXEC_SLIM)
static int cmd_memory(csp_rt_t* st, int argc, char* argv[]);
static int cmd_commit(csp_rt_t* st, int argc, char* argv[]);
static int cmd_quit(csp_rt_t* st, int argc, char* argv[]);
static int cmd_latch(csp_rt_t* st, int argc, char* argv[]);
static int cmd_settings(csp_rt_t* st, int argc, char* argv[]);
static int cmd_save(csp_rt_t* st, int argc, char* argv[]);
static int cmd_load(csp_rt_t* st, int argc, char* argv[]);
static int cmd_images(csp_rt_t* st, int argc, char* argv[]);
static int cmd_pause(csp_rt_t* st, int argc, char* argv[]);
static int cmd_step(csp_rt_t* st, int argc, char* argv[]);
#endif /* !CSP_REXEC_SLIM */
static int cmd_dump(csp_rt_t* st, int argc, char* argv[]);
static uint32_t ram_free(csp_rt_t* st);
#if defined(CSP_HAVE_FIRED)
#if !defined(CSP_REXEC_SLIM)
static int cmd_clock(csp_rt_t* st, int argc, char* argv[]);
#endif /* !CSP_REXEC_SLIM */
#endif
#if defined(CSP_FAULTS) && !defined(CSP_REXEC_SLIM)
static int cmd_fault(csp_rt_t* st, int argc, char* argv[]);
#endif
#if defined(CSP_HAVE_FLASH)
#if !defined(CSP_REXEC_SLIM)
static int cmd_upgrade(csp_rt_t* st, int argc, char* argv[]);
#endif /* !CSP_REXEC_SLIM */
#endif
#if !defined(CSP_REXEC_SLIM)
static int cmd_live(csp_rt_t* st, int argc, char* argv[]);
static int cmd_resume(csp_rt_t* st, int argc, char* argv[]);
static int cmd_onewire(csp_rt_t* st, int argc, char* argv[]);
#endif /* !CSP_REXEC_SLIM */
#if defined(CSP_HAVE_REBOOT)
static int cmd_reboot(csp_rt_t* st, int argc, char* argv[]);
#endif
#if defined(CSP_WATCHDOG)
#if !defined(CSP_REXEC_SLIM)
static int cmd_hang(csp_rt_t* st, int argc, char* argv[]);
#endif /* !CSP_REXEC_SLIM */
#endif

// name and help point into FLASH (strings.tab); the table itself stays in RAM.
// Moving the whole table would put the FUNCTION POINTERS in flash too, and
// ro_ptr is a 16-bit pgm_read_word -- on a mega2560 (256K flash) a function
// pointer does not fit in 16 bits. That is the same trap as the packed
// csp_func_t that HardFaulted this project once. So: text out, pointers stay.
// A rexec node lists its commands without the words: the host knows them.
// And the slim one has two, the protocol a host speaks: /dump and /patch.
#if defined(CSP_REXEC)
#define H(h) ros_null
#else
#define H(h) h
#endif

static const csp_cmd_t builtin_cmds[] = {
#if defined(CSP_REXEC_SLIM)
    { ros_cmd_dump,   ros_null,      cmd_dump },
    { ros_cmd_patch,  ros_null,      cmd_patch },
#else
    { ros_cmd_help,   H(ros_h_help),    cmd_help },
    { ros_cmd_query,  NULL,        cmd_help },
#if defined(CSP_HAVE_LISTING)
    { ros_cmd_list,   H(ros_h_list),    cmd_list },
    { ros_cmd_state,  H(ros_h_state),   cmd_state },
#endif /* CSP_HAVE_LISTING */
    { ros_cmd_memory, H(ros_h_memory),  cmd_memory },
    { ros_cmd_images, H(ros_h_images),  cmd_images },
    { ros_cmd_dump,   H(ros_h_dump),    cmd_dump },
    { ros_cmd_pause,  H(ros_h_pause),   cmd_pause },
    { ros_cmd_step,   H(ros_h_step),    cmd_step },
#if defined(CSP_HAVE_FIRED)
    { ros_cmd_clock,  H(ros_h_clock),   cmd_clock },
#endif
#ifdef CSP_FAULTS
    { ros_cmd_fault,  H(ros_h_fault),   cmd_fault },
#endif
#if defined(CSP_HAVE_FLASH)
    { ros_cmd_upgrade, H(ros_h_upgrade), cmd_upgrade },
#endif
    { ros_cmd_live,   H(ros_h_live),    cmd_live },
    { ros_cmd_resume, H(ros_h_resume),  cmd_resume },
    { ros_cmd_onewire, H(ros_h_onewire), cmd_onewire },
    { ros_cmd_reset,  H(ros_h_reset),   cmd_reset },
    { ros_cmd_clear,  H(ros_h_clear),   cmd_clear },
    { ros_cmd_undo,   H(ros_h_undo),    cmd_undo },
    { ros_cmd_patch,  H(ros_h_patch),   cmd_patch },
    { ros_cmd_latch,  H(ros_h_latch),   cmd_latch },
    { ros_cmd_commit, H(ros_h_commit),  cmd_commit },
    { ros_cmd_settings, H(ros_h_settings), cmd_settings },
    { ros_cmd_save,   H(ros_h_save),    cmd_save },
    { ros_cmd_load,   H(ros_h_load),    cmd_load },
    { ros_cmd_quit,   H(ros_h_quit),    cmd_quit },
    { ros_cmd_exit,   NULL,        cmd_quit },
#if defined(CSP_WATCHDOG)
    { ros_cmd_hang,   NULL,        cmd_hang },    // not in /help: a test
#endif
#endif
#if defined(CSP_HAVE_REBOOT)
    { ros_cmd_reboot, H(ros_h_reboot), cmd_reboot },
#endif
    { NULL, NULL, NULL }
};

#if defined(CSP_HAVE_REBOOT)
// Unsaved work is lost, as with /upgrade: refused unless `force' says the
// RAM program is expendable.
static int cmd_reboot(csp_rt_t* st, int argc, char* argv[])
{
    (void)argv;
    if ((argc < 1) &&
	(((uvalue_t)(st->ps.nd - st->rom_nd) != (uvalue_t)st->ee_nd) ||
	 ((uvalue_t)(st->ps.nn - st->rom_nn) != (uvalue_t)st->ee_nn))) {
	csp_print_line("ERR unsaved -- /save first, or add: force");
	return CSP_CMD_OK;
    }
    csp_print_line("rebooting");
    csp_port_reboot();
    return CSP_CMD_OK;
}
#endif

#if defined(CSP_WATCHDOG)
// Stop the loop on purpose, so the watchdog's reset can be seen to happen --
// the only way to know it is there before the day it is needed.
static int cmd_hang(csp_rt_t* st, int argc, char* argv[])
{
    volatile int forever = 1;
    (void)st; (void)argc; (void)argv;
    csp_print_line("hanging -- the watchdog should reset the board");
    while (forever)
	;
    return CSP_CMD_OK;
}
#endif

#if !defined(CSP_REXEC_SLIM)
static int cmd_help(csp_rt_t* st, int argc, char* argv[])
{
    (void)st; (void)argv;
    csp_print_line("Commands:");
    for (const csp_cmd_t* c = builtin_cmds; c->name; c++) {
	if (c->help) {
	    int len;
	    csp_print_blank();
	    csp_print_char('/');
	    csp_print_rostr(c->name);       // name/help are in flash
	    if (ro_byte((const uint8_t*)c->help)) {   // rexec: names only
		len = ro_strlen(c->name);
		while (len++ < 10) csp_print_blank();
		csp_print_rostr(c->help);
	    }
	    csp_println();
	}
    }
    return CSP_CMD_OK;
}

// One device found by /onewire, as a line to type back in: the id goes in
// a string #param per sensor, and only the program knows which -- so the
// name is left as `?` for whoever pastes it to fill in.
static void onewire_found(const uint8_t* rom)
{
    int k;
    csp_print_lit("> ?Rom = \"");
    for (k = 0; k < 8; k++)
	csp_print_hex2(rom[k]);
    csp_print_line("\"");
}

// /onewire <port>:<pin> -- what is on the wire, as lines to paste. A ROM id is
// on a label nobody keeps, so the bus is asked: Search ROM walks the id tree
// and every device answers.
static int cmd_onewire(csp_rt_t* st, int argc, char* argv[])
{
    char* colon;
    uint8_t onewire_port, onewire_pin;
    int n;
    (void)st;

    // `0:5` arrives whole or split at the colon, depending on the reader:
    // take it either way, and `0 5` too.
    // argv[0] is the first ARGUMENT here, not the command.
    if ((argc >= 1) && ((colon = strchr(argv[0], ':')) != NULL) && colon[1])
	onewire_pin = (uint8_t)atoi(colon + 1);
    else if ((argc >= 3) && (argv[1][0] == ':'))
	onewire_pin = (uint8_t)atoi(argv[2]);
    else if ((argc >= 2) && (argv[1][0] >= '0') && (argv[1][0] <= '9'))
	onewire_pin = (uint8_t)atoi(argv[1]);
    else {
	csp_print_line("usage: /onewire <port>:<pin>");
	return CSP_CMD_OK;
    }
    if ((argv[0][0] < '0') || (argv[0][0] > '9')) {
	csp_print_line("usage: /onewire <port>:<pin>");
	return CSP_CMD_OK;
    }
    onewire_port = (uint8_t)atoi(argv[0]);
    n = csp_onewire_search(onewire_port, onewire_pin, onewire_found);
    if (n < 0)
	csp_print_line("no 1-Wire bus on this board");
    else if (n == 0)
	csp_print_line("nothing answered");
    return CSP_CMD_OK;
}

#if defined(CSP_HAVE_LISTING)
//
// /list [filter]
//
// List rules
//
// /list LED1 LED2        write to LED1 or LED2
// /list ?A               depend on A (A is in the condition)
// /list ?A ?B            depend on A and B
// /list LED1 ?A ?B :Run  write to LED1 and depend on A and B in state Run
// /list :Fail            list rules in state Fail
//
#define MAX_FILTER 8  // MAX 32 (bitmasks)

typedef struct _filter_var_t {
    index_t ix;   // variable/constant/digital/analog/state-num
    char    typ;  // '?' in condition ' ' in body, ':' state
} filter_var_t;

// lookup filter index from var index or state number
static int lookup_filter(index_t ix, int cnd, filter_var_t* fv, int nf)
{
    int i = 0;
    while(i < nf) {
	if (ix == fv[i].ix) {
	    if ((cnd==1) && (fv[i].typ=='?'))
		return i;
	    // a bare name (typ ' ') matches wherever the var is referenced --
	    // in the body (cnd 0) OR the condition (cnd 1). '?' stays condition-only.
	    if (((cnd==0)||(cnd==1)) && (fv[i].typ==' '))
		return i;
	    if ((cnd == 2) && ((fv[i].typ=='?')||(fv[i].typ==' ')))
		return i;
	    if ((cnd == 3) && (fv[i].typ==':'))
		return i;
	}
	i++;
    }
    return -1;
}

static int is_fvar(index_t ix, int cnd, filter_var_t* fv, int nf)
{
    return (lookup_filter(ix, cnd, fv, nf) >= 0);
}

// The leading column of a /list line: "%3d R  " for a rule, "    R  " for a
// declaration (nothing to number). Same width either way, so the two kinds line
// up. Pass no <= 0 for the blank form. A disabled rule gets '!' in place of the
// trailing space, so the mark sits in its own column and nothing shifts.
//
// The NUMBER is 1-based and counts OP_RULE in instruction order, leaving out
// the formulas and bindings (csp_is_rule). Every rule
// emits one -- an unguarded rule gets an always-true LI first (see the cnd < 0
// branch in asm_rule) -- so the sequence has no holes and matches what a user
// counts on screen. Deliberately NOT the reactive ordinal from number_rules,
// which also numbers module entries and the implicit body at each range base.
//
// The SEGMENT comes from the OP_RULE's own ip, not from the body start. The
// body start is only reset at OP_NEXT/ENTER/LEAVE, so if the ROM range does not
// happen to end on one, it stays below rom_nn while the walk has already moved
// into RAM -- which is what tagged RAM rules as [ROM].
//
// F = flash/ROM (baked into the firmware, survives everything).
// E = RAM, and eeprom holds a copy -- /clear drops it from RAM, the next boot or
//     a /load brings it straight back.
// R = RAM only. Nothing else holds a copy: /clear or a power cut loses it.
//
// E vs R is the question you actually want answered before typing /clear, and it
// cannot be read off the segment alone -- both live in the same RAM patch. The
// watermark in st->ee_* is what separates them.
//
// The tag used to be printed as a LEADING column, which made every line
// unpasteable: you had to strip "  1 R  " by hand before it was source again.
// It is now remembered here and emitted by list_eol() as a trailing comment, so
// a listing can be selected in one terminal and pasted straight into another --
// which is how a program actually gets copied off a board in the field.
static int list_no, list_seg, list_off, list_pending;

static void list_column(int no, int seg, int off)
{
    list_no = no; list_seg = seg; list_off = off;
    list_pending = 1;
}

// Segment tag for a DECLARATION at logical index i, and for an INSTRUCTION at
// logical position n. Both take the same shape: below the ROM count it is flash,
// otherwise its distance above the RAM base decides whether the eeprom copy
// reaches it. Signed throughout -- the sys area (the implicit State) sits between
// rom_nd and the RAM base, so the subtraction can legitimately go negative.
static int decl_seg(csp_rt_t* st, sindex_t i)
{
    sindex_t ram;
    if (i < (sindex_t)st->rom_nd)
	return 'F';
    if ((ram = i - (sindex_t)CSP_BASE_ND(st)) < 0)
	return 'R';                  // runtime-internal, never actually listed
    return (ram < (sindex_t)st->ee_nd) ? 'E' : 'R';
}

static int instr_seg(csp_rt_t* st, sindex_t n)
{
    sindex_t ram;
    if (n < (sindex_t)st->rom_nn)
	return 'F';
    if ((ram = n - (sindex_t)CSP_BASE_NN(st)) < 0)
	return 'R';
    return (ram < (sindex_t)st->ee_nn) ? 'E' : 'R';
}

// End a listing line: the trailing tag comment, then the newline. With nothing
// pending it is a plain newline, so it is safe to use as the line terminator
// everywhere in the listing -- a line that never set a tag simply gets none.
static void list_eol(void)
{
    if (list_pending) {
	csp_print_lit("  // ");
	if (list_no > 0) {
	    csp_print_uint(list_no);
	    csp_print_blank();
	}
	csp_print_char(list_seg);
	if (list_off)
	    csp_print_char('!');
	list_pending = 0;
    }
    csp_println();
}

// find a #module declaration by name (for /list <Module> scoping)
static index_t find_module(csp_rt_t* st, const char* name)
{
    int i;
    int len = (int)strlen(name);
    for (i = csp_next_of_type(st, 0, DECL_MODULE); i < st->ps.nd;
	 i = csp_next_of_type(st, (index_t)(i + 1), DECL_MODULE)) {
	if (csp_str_eq(st, decl(st,i,name), name, len))
	    return MAKE_INDEX(0, i);
    }
    return BAD_INDEX;
}

static void print_decl(decl_t d)
{
    csp_print_char('#');
    switch(d) {
    case DECL_MODULE: csp_print_rostr(ros_module); break;
    case DECL_VARIABLE:	csp_print_rostr(ros_variable); break;
    case DECL_CONSTANT:	csp_print_rostr(ros_constant); break;
    case DECL_TIMER:	csp_print_rostr(ros_timer); break;
    case DECL_ANALOG:	csp_print_rostr(ros_analog); break;
    case DECL_DIGITAL:	csp_print_rostr(ros_digital); break;
    case DECL_BUFFER:   csp_print_rostr(ros_buffer); break;
    case DECL_FIELD:      csp_print_rostr(ros_field); break;
    case DECL_STATES:   csp_print_rostr(ros_states); break;	
    case DECL_NONE:     csp_print_rostr(ros_none); break;
    case DECL_IN:       csp_print_rostr(ros_in); break;
    case DECL_END:      csp_print_rostr(ros_end); break;
    case DECL_OBJECT:
    case DECL_VIEW:
	csp_print_rostr(ros_undefined); break;
    case DECL_ROUTE:    csp_print_rostr(ros_route); break;
    // DECL_AVAIL is the "next free type" counter, and taking DECL_ROUTE made it
    // equal to DECL_END_MARK -- so it can no longer be a case of its own.
    case DECL_END_MARK:
	break;
    }    
    csp_print_blank();    
}

// print a leaf name (by logical string position), qualified as Mod.name when
// inside a module. mod == 0 means global. Segment-aware (ROM flash or RAM).
// A member is printed with its BARE name. The enclosing "#module M" line
// already says which module it belongs to, and "M.A" is a display convention
// that is not valid input -- with it, a module body could be read but never
// pasted back. mod is kept in the signature because the caller knows the
// context and a future format may want it again.
static void list_name(csp_rt_t* st, sindex_t mod, sindex_t name)
{
    (void)mod;
    csp_print_str_at(st, name);
}

static void print_decl_and_name(csp_rt_t* st, decl_t d, sindex_t mod, sindex_t name)
{
    print_decl(d);
    list_name(st, mod, name);
}

static rostring_t fmt_trigger(trigger_t t)
{
    switch (t) {
    case IRQ_RISING:  return ros_rising;
    case IRQ_FALLING: return ros_falling;
    case IRQ_BOTH:    return ros_both;
    case IRQ_HIGH:    return ros_high;
    case IRQ_LOW:     return ros_low;
    case IRQ_READY:   return ros_ready;
    default:          return ros_none;
    }
}

// `[N]` after the name of an array's head. Nothing for a plain declaration.
static void list_array_len(csp_rt_t* st, int i)
{
    uint16_t alen = csp_array_len(st, i);
    if (alen > 1) {
	csp_print_char('[');
	csp_print_uint(alen);
	csp_print_char(']');
    }
}

// `port:pin` for a device, or the whole spec for a device ARRAY -- consecutive
// elements collapse back into `a..b` and a jump starts a new group, so
// `9:0..9` and `0:1..5,7,9` come out as they went in. Each element holds its own
// port and pin, so this reads them rather than assuming anything about the
// order -- and a PORT change both ends the run in progress and prints itself,
// without which `0:2,1:5,2:6` listed as `0:2,5..7`: three ports collapsed into
// one range on the strength of the pin numbers alone.
// list_pin_spec is a WORD now (utils/words.terms). The console calls are
// `pure` natives -- they take no runtime, so the bytecode wrapper does not
// pass one.
#define list_pin_spec(st, i, d) \
    ((void)csp_list_pin_spec((st), (index_t)(i), (index_t)(d)))

// Two spaces per nesting level. A module's members and its rules share it, so a
// block reads as the unit it is instead of a flat list with a "Mod: " prefix on
// half the lines -- and the prefix was not source you could paste back.
static void list_indent(int n)
{
    while (n-- > 0) { csp_print_blank(); csp_print_blank(); }
}

// The filter set /list was given, so the rule walk can be run over a RANGE
// instead of only over the whole program -- which is what lets a module's rules
// be listed inside its own block.
typedef struct {
    filter_var_t* filt;
    int           nf;
    uint32_t      cmask;    // condition-filter variables (filter index bitmask)
    uint32_t      bmask;    // body-filter variables
    // States named with `:S`, as a bitmask over state NUMBERS. A rule matches
    // when its `#in` block covers one of them -- that is what "runs in S" means.
    // Separate from filt[], which is keyed on declaration index: a state number
    // is not one, and squeezing it in there is why the ':' filter never worked.
    uint32_t      smask;
    const char*   scope;    // restrict to this module, NULL for everything
    // Called before the FIRST line this walk prints, or not at all. The module
    // wrapper is held back the same way an `#in` header is -- and its rules are
    // printed from in here, so the walk has to be able to flush it.
    void (*flush)(csp_rt_t*, void*);
    void*         flush_arg;
} list_ctx_t;

// The `#in <states>` line itself, from st->list_states. The caller has already
// emitted the tag column and the indent -- this is only the text, so the eager
// and the deferred paths cannot render it differently.
// `#when <condition>`. The condition is rendered from the instructions the gate
// left behind, the same way a rule's `?` clause is -- so what comes out is what
// went in, which is the contract /list has to keep for /save and for a ROM.
// Does the (N)INSTATE run starting at j end in an INSTATE? That is what makes it
// an `#in` chain rather than a `#when` gate; see the call site.
// gate_is_in is a WORD now: utils/words.terms. See src/csp_words.c.

static void list_when_header(csp_rt_t* st, int from, int gate)
{
    csp_print_char('#');
    csp_print_rostr(ros_when);
    csp_print_blank();
    csp_print_when(st, from, gate);
    list_eol();
}

static void list_in_header(csp_rt_t* st, int indent)
{
    int k;
    (void)indent;
    csp_print_lit("#in");
    for (k = 0; k < st->list_nstate; k++) {
	sindex_t np = state_name_pos(st, st->list_states[k]);
	csp_print_blank();
	if (np > 0)
	    csp_print_str_at(st, np);
    }
    list_eol();
}

// List the rules in instructions [from, to), numbering them from `first`, and
// return the number the next rule would get. Segment and number come from the
// OP_RULE -- see list_column.
//
// `skip_modules`: at the top level a module's body is walked only to COUNT its
// rules, because they were already printed inside the `#module ... #end` block.
// The numbers stay absolute either way, so #disable means the same thing.
// `indent`: two spaces per level, so a module's rules line up with its members.
static int list_rules(csp_rt_t* st, list_ctx_t* c, int from, int to,
		      int indent, int skip_modules)
{
    int i, f;
    int cnd;         // in condition part
    int rule;        // rule start index (in condition part)
    int rule_pos;    // ip of this body's OP_RULE, -1 if it has none
    int rule_no;     // user-facing rule number, 1-based
    int block_end;   // ip past the current #in block, -1 if not in one
    // A `#in` header is printed LAZILY -- when the first rule inside it actually
    // survives the filter -- and the matching `#end` only if the header went out.
    // Printed eagerly, a filtered listing was mostly scaffolding: `/list Red` on
    // the traffic example gave eight `#in X` / `#end` pairs with nothing between
    // them, more lines of empty block than of matching rule.
    int block_gate;  // ip of the gate whose `#in` is still unprinted, -1 if none
    // For a #when block, where its CONDITION's instructions start (-1 = this is
    // an #in, or no block). The gate itself only says which register to read;
    // the code that filled it runs from the end of the previous rule.
    int block_when;
    int block_shown; // 1 once this block's `#in` has been printed
    // ENCLOSING blocks, innermost last. #when nests -- lib/analog.csp puts one
    // inside another -- so the four fields above are the INNERMOST block and
    // this is what to go back to when it closes. Without it the outer `#end`
    // was never printed and the inner rules were indented one level short.
    struct { int end, gate, when, shown; } stk[CSP_MAX_BLOCK + 1];
    int depth;
    uint32_t fbits;  // variables/states present in this rule (by filter index)
    sindex_t cur_mod = 0;

    rule = from;
    i  = rule;
    cnd = 1;
    rule_pos = -1;
    rule_no = 0;
    fbits = 0;
    block_end = -1;
    block_gate = -1;
    block_when = -1;
    block_shown = 0;
    depth = 0;
    st->list_nstate = 0;
    // Rules are numbered by absolute position, so a range starting part-way in
    // has to know how many came before it.
    for (f = 0; f < from; f++) {
	if (csp_iop(st, f) == OP_SEGMENT) {
	    f += instr(st, f, sg_num);      // the loop's f++ steps past the header
	    continue;
	}
	if (csp_is_rule(st, f))
	    rule_no++;
    }
    while (i < to) {
	// Identifier text, not code: step the whole run. Read as instructions
	// its characters look like a gate or a rule, and the listing either
	// invents a block or -- as it did -- loses the real one that followed.
	if (csp_iop(st, i) == OP_SEGMENT) {
	    i += instr(st, i, sg_num) + 1;
	    continue;
	}
	// Close a finished #in block: print `#end` (no number), leave the state.
	// Only when its `#in` was printed -- an empty block writes neither half.
	// One `#end` per level: a nested block closes at the same ip as the one
	// around it when it is the last thing in it, so this is a while.
	while ((block_end >= 0) && (i >= block_end)) {
	    if (block_shown) {
		list_column(0, instr_seg(st, i), 0);
		// Same level its `#when`/`#in` went out at: the header was
		// printed with the depth this block sits at, and the pop below
		// has not happened yet.
		list_indent(indent + depth);
		print_decl(DECL_END);
		list_eol();
	    }
	    if (depth > 0) {
		depth--;
		block_end   = stk[depth].end;
		block_gate  = stk[depth].gate;
		block_when  = stk[depth].when;
		block_shown = stk[depth].shown;
	    }
	    else {
		block_end = -1;
		block_gate = -1;
		block_when = -1;
		block_shown = 0;
	    }
	    st->list_nstate = 0;
	}
	// A #when's #else: the then-part ends in `LI t,1 ; INSTATE t,0', the
	// jump past the else-part, and the #when's gate skips to just after it
	// (csp_parse_else). Nothing else makes that pair, so where a #when's
	// block ends right behind one, it is the #else -- and the block goes on
	// to where the INSTATE jumps.
	if ((block_when >= 0) && (i + 2 == block_end) &&
	    (csp_iop(st, i) == OP_LI) && (csp_iop(st, i+1) == OP_INSTATE) &&
	    (instr(st, i+1, in_imm) == 0)) {
	    if (block_shown) {
		list_column(0, instr_seg(st, i), 0);
		list_indent(indent + depth);
		csp_print_char('#');
		csp_print_rostr(ros_else);
		list_eol();
	    }
	    block_end = i + 1 + instr(st, i+1, in_nxt);
	    block_gate = i + 1;
	    i += 2;
	    rule = i;
	    continue;
	}
	// A #when gate: the condition, then ONE OP_NINSTATE against zero whose
	// nxt skips the block. Told apart from an #in chain by coming FIRST --
	// an #in gate is `LD State` immediately before its (N)INSTATE run, and
	// that shape is matched below, so a bare NINSTATE reaching here is a
	// #when. The condition renders from where the last rule ended.
	if ((csp_iop(st, i) == OP_NINSTATE) && (instr(st, i, in_imm) == 0)) {
	    if ((block_end >= 0) && (depth < CSP_MAX_BLOCK)) {
		stk[depth].end   = block_end;   // remember the block around us
		stk[depth].gate  = block_gate;
		stk[depth].when  = block_when;
		stk[depth].shown = block_shown;
		depth++;
	    }
	    block_end = i + instr(st, i, in_nxt);
	    block_gate = i;
	    block_when = rule;         // where the condition's code starts
	    block_shown = 0;
	    st->list_nstate = 0;
	    if (!c->nf && !c->scope && !c->smask) {
		list_column(0, instr_seg(st, i), 0);
		list_indent(indent + depth);
		list_when_header(st, block_when, i);
		block_shown = 1;
	    }
	    i++;
	    rule = i;
	    continue;
	}
	// A block gate is `LD State ; NINSTATE* ; INSTATE` (open_in_block). Emit
	// `#in <states>` from the chain, arm block_end, and let list_states drop
	// the per-rule State guard. The whole gate is consumed here, never listed.
	// AN #in CHAIN ALWAYS ENDS IN AN INSTATE -- open_in_block emits the last
	// state that way, and a single state emits only that. A #when gate is one
	// NINSTATE against zero and nothing else. The two have the SAME two
	// instruction shape when a #when's condition is a plain variable (`LD X ;
	// NINSTATE 0`), which listed as `#in INIT` because state 0 is INIT.
	//
	// Testing gsx instead would be wrong: a module's #in gates on the
	// MODULE's own State, a different declaration, and that block still has
	// to list as `#in`.
	if ((csp_iop(st, i) == OP_LD) && (i+1 < to) &&
	    ((csp_iop(st, i+1) == OP_NINSTATE) ||
	     (csp_iop(st, i+1) == OP_INSTATE)) &&
	    csp_gate_is_in(st, (index_t)(i+1), (index_t)to)) {
	    int j = i + 1;
	    int ns = 0;
	    while ((j < to) && (csp_iop(st, j) == OP_NINSTATE)) {
		if (ns < MAX_IN_STATES) st->list_states[ns++] = instr(st, j, in_imm);
		j++;
	    }
	    // terminating INSTATE
	    if (ns < MAX_IN_STATES) st->list_states[ns++] = instr(st, j, in_imm);
	    st->list_nstate = ns;
	    // With a filter: remembered, not printed -- the header goes out with
	    // the first rule inside it that survives. Without one: printed now,
	    // because an unfiltered listing is a faithful rendering of the program
	    // and `#in fail` with nothing in it is something the source SAYS.
	    // Empty blocks are noise when they are empty because of the filter,
	    // not when they are empty in the program.
	    //
	    // list_states/list_nstate are set either way: the rule renderer reads
	    // them to drop the per-rule State guard.
	    // The same push a #when does: the two nest in each other, so an #in
	    // opening inside an open block must not overwrite it.
	    if ((block_end >= 0) && (depth < CSP_MAX_BLOCK)) {
		stk[depth].end   = block_end;
		stk[depth].gate  = block_gate;
		stk[depth].when  = block_when;
		stk[depth].shown = block_shown;
		depth++;
	    }
	    block_end = j + instr(st, j, in_nxt);
	    block_gate = i;
	    block_when = -1;
	    block_shown = 0;
	    if (!c->nf && !c->scope && !c->smask) {
		list_column(0, instr_seg(st, i), 0);
		list_indent(indent + depth);
		list_in_header(st, indent);
		block_shown = 1;
	    }
	    i = j + 1;                  // resume after the whole gate
	    rule = i;
	    continue;
	}
	switch(csp_iop(st, i)) {
	case OP_ENTER:
	    if (skip_modules) {
		// Already listed inside its own block. Count past it so the
		// numbering of what follows is unchanged, and resume after the
		// matching OP_LEAVE (e.num = instructions between the two).
		int body_n = instr(st, i, e_num);
		int j;
		for (j = i+1; j < i+1+body_n; j++)
		    if (csp_is_rule(st, j))
			rule_no++;
		i = i + body_n + 2;
	    }
	    else {
		cur_mod = decl_name_pos(st, MAKE_INDEX(0, instr(st, i, e_mx)));
		i++;
	    }
	    rule = i;
	    break;
	case OP_LEAVE:
	    cur_mod = 0;
	    i++; rule = i;
	    break;
	case OP_RULE:
	    cnd=0; rule_pos = i; i++;
	    if (csp_is_rule(st, rule_pos))
		rule_no++;
	    break;
	case OP_NEXT:
	    cnd=1; i++;
	    {
		// Guard each mask: a zero mask must NOT vacuously pass (the old
		// `(fbits&0)==0` bug made a bare filter list every rule). Only-":"
		// state filters (cmask==bmask==0) keep the legacy show-all.
		int show = (c->nf==0)
		    || (c->cmask && ((fbits&c->cmask)==c->cmask))
		    || (c->bmask && ((fbits&c->bmask)!=0))
		    || (c->cmask==0 && c->bmask==0);
		if (c->scope && !(cur_mod && csp_str_eq(st, cur_mod, c->scope, strlen(c->scope))))
		    show = 0;
		// `:S` -- does this rule RUN in S? Its enclosing block's states
		// answer that, and they are already collected for the renderer.
		// A rule with no block is the implicit NORMAL+ one, which runs
		// in INIT and NORMAL and nowhere else.
		// Which States does this rule RUN in? Three cases, and the listing
		// cannot tell the last two apart from the block list alone -- both
		// have none -- so the OP_RULE's `implicit` flag decides.
		if (c->smask && (rule_pos >= 0)) {
		    uint32_t rs;
		    if (st->list_nstate) {          // inside an #in block
			int k;
			rs = 0;
			for (k = 0; k < st->list_nstate; k++)
			    rs |= (1u << (st->list_states[k] & 31));
		    }
		    else if (instr(st, rule_pos, r_implicit))
			rs = (1u<<STATE_INIT) | (1u<<STATE_NORMAL);  // bare NORMAL+
		    else
			rs = 0xffffffffu;           // module body: ungated, any State
		    if (!(rs & c->smask))
			show = 0;
		}
		// A `#local ... in` binding lists on its object's line (see
		// DECL_OBJECT), where it was written and where it has to go back:
		// pasted as a rule of its own it would run AFTER the instance,
		// a cycle late.
		if (show && (rule_pos >= 0) && csp_rule_binding(st, rule_pos))
		    show = 0;
		// ...and a #local ... out's formula lists on its declaration.
		if (show && (rule_pos >= 0) &&
		    (csp_rule_defines_out(st, rule_pos) >= 0))
		    show = 0;
		if (show && (rule_pos >= 0)) {
		    // Anything above us that is still pending -- the enclosing
		    // `#module` wrapper -- goes out first. One call site: an `#in`
		    // header only ever prints from here too.
		    if (c->flush)
			c->flush(st, c->flush_arg);
		    // First surviving rule of a block: its `#in` header, held back
		    // until now, goes out immediately above it.
		    if ((block_gate >= 0) && !block_shown) {
			list_column(0, instr_seg(st, block_gate), 0);
			list_indent(indent);
			if (block_when >= 0)
			    list_when_header(st, block_when, block_gate);
			else
			    list_in_header(st, indent);
			block_shown = 1;
		    }
		    // A formula is not a rule: no number, nothing to disable.
		    if (csp_rule_binds(st, rule_pos))
			list_column(0, instr_seg(st, rule_pos), 0);
		    else
			list_column(rule_no, instr_seg(st, rule_pos),
				    (rule_no <= MAX_DIS_RULES) &&
				    bitset_tst(st->dis_rule, rule_no-1));
		    // One level deeper inside an #in block, so a listing nests the
		    // way the source does instead of running flat under the gate.
		    list_indent(indent + depth + ((block_end >= 0) ? 1 : 0));
		    csp_print_rule(st, rule);
		    list_eol();
		}
	    }
	    fbits = 0;
	    rule = i;  // start new rule
	    rule_pos = -1;
	    break;
	case OP_LD:
	case OP_LDP:
	    if (c->nf) {
		if ((f = lookup_filter(instr(st, i, m_mem), cnd, c->filt, c->nf)) >= 0)
		    fbits |= (1 << f);
	    }
	    i++;
	    break;
	case OP_STIMP:
	case OP_ST:
	case OP_STP:
	    if (c->nf) {
		if ((f = lookup_filter(instr(st, i, m_mem), cnd, c->filt, c->nf)) >= 0)
		    fbits |= (1 << f);
	    }
	    i++;
	    break;
	case OP_STI:  // immediate store: memory index in the .mi arm
	    if (c->nf) {
		if ((f = lookup_filter(instr(st, i, mi_mem), cnd, c->filt, c->nf)) >= 0)
		    fbits |= (1 << f);
	    }
	    i++;
	    break;
	default: i++; break;
	}
    }
    // Blocks that ran to the end of the range still need their `#end` -- but
    // again only where the header was printed. A LOOP, because they nest and
    // the innermost one closing at `to` means every one around it does too:
    // `#when X / #when Y / Z=7 / #end / #end` at the end of a program wrote a
    // single `#end` and listed back as one block.
    while (block_end >= 0) {
	if (block_shown) {
	    list_column(0, instr_seg(st, to - 1), 0);
	    list_indent(indent + depth);
	    print_decl(DECL_END);
	    list_eol();             // csp_print_line here left the tag pending
	}
	if (depth == 0)
	    break;
	depth--;
	block_end   = stk[depth].end;
	block_shown = stk[depth].shown;
    }
    st->list_nstate = 0;
    return rule_no;
}


// A value as it would be WRITTEN in source. Only strings differ from
// csp_print_value: a listing has to be pasteable, and `= World` reads as a
// reference to something named World. /state leaves them bare -- that is a value
// column, not source.
// `X <- expr' for every #local ... in of object m, on its `#M m' line. The
// rules they compiled to are found by their target (csp_rule_binding); each is
// an unconditional rule, so it starts at the `LI r,-1' in front of its OP_RULE.
static void list_bindings(csp_rt_t* st, int m)
{
    int ri;
    for (ri = 0; ri < st->ps.nn; ri++) {
	if (csp_iop(st, ri) == OP_SEGMENT) {
	    ri += instr(st, ri, sg_num);    // the loop's ri++ steps past it
	    continue;
	}
	if ((csp_iop(st, ri) == OP_RULE) && (csp_rule_binding(st, ri) == m)) {
	    int start = ((ri > 0) && (csp_iop(st, ri - 1) == OP_LI)) ? ri - 1 : ri;
	    index_t mem;
	    value_t v;
	    // The default, bound for an instance that left it unbound: saying
	    // nothing says the same thing, and is what was written.
	    if (csp_rule_const_store(st, ri, &mem, &v) &&
		(decl(st, mem, dir) == DIR_INOUT) &&
		(decl(st, mem, va_init).u == v.u))
		continue;
	    csp_print_blank();
	    csp_print_binding(st, start);
	}
    }
}

// A #local ... out's formula, from the one rule that defines it.
static void list_formula(csp_rt_t* st, index_t di)
{
    int ri;
    for (ri = 0; ri < st->ps.nn; ri++) {
	if (csp_iop(st, ri) == OP_SEGMENT) {
	    ri += instr(st, ri, sg_num);
	    continue;
	}
	if ((csp_iop(st, ri) == OP_RULE) &&
	    (csp_rule_defines_out(st, ri) == (int)di)) {
	    int start = ((ri > 0) && (csp_iop(st, ri - 1) == OP_LI)) ? ri - 1 : ri;
	    csp_print_formula(st, start);
	    return;
	}
    }
}

// A declaration's start value. A float's is IEEE bits.
static void list_value(csp_rt_t* st, vtype_t vt, value_t val)
{
    if (CSP_MASK(vt, TYPE_BITS) == V_FLOAT)
	val.f = fv_from_ieee(val.u);
    if (vt == V_STRING) {
	csp_print_char('"');
	if (val.s > 0)
	    csp_print_str_at(st, val.s);
	csp_print_char('"');
	return;
    }
    csp_print_value(st, vt, val);
}

// The `#module M` wrapper, held back until something inside it prints. See the
// DECL_MODULE arm in cmd_list.
typedef struct {
    sindex_t st_name;   // module name position
    int      seg;       // its segment, for the tag column
    int      pending;   // 1 = seen, not yet printed
} mod_pending_t;

static void mod_flush(csp_rt_t* st, void* arg)
{
    mod_pending_t* mp = (mod_pending_t*)arg;
    if (!mp->pending)
	return;
    mp->pending = 0;
    list_column(0, mp->seg, 0);
    print_decl(DECL_MODULE);
    csp_print_str_at(st, mp->st_name);
    list_eol();
}

// An endpoint number as written: a #param by its name (`tcp Port'), else
// the number, in hex for a CAN id.
static void list_ep(csp_rt_t* st, uint32_t ep, int hex)
{
    if (CSP_EP_IS_PARAM(ep))
	csp_print_str_at(st, decl_name_pos(st, CSP_EP_DECL(ep)));
    else if (hex)
	csp_print_hex(ep);
    else
	csp_print_uint(ep);
}

static int cmd_list(csp_rt_t* st, int argc, char* argv[])
{
    mod_pending_t mp = { 0, 0, 0 };
    int i;
    index_t ix;
    int nf = 0;   // number of filters
    filter_var_t filt[MAX_FILTER];
    int f;
    uint32_t cmask;  // condition filter variables (filter index bitmask)
    uint32_t bmask;  // body filter variables (filter index bitmask)
    uint32_t smask;  // states named with :S (bitmask over state numbers)
    list_ctx_t ctx;  // what list_rules needs to honour the same filters
    int sys_skip = 0;// declarations of the built-in Sys block still to skip
    int mod_decl = 0;// decl index of the module block being listed
    const char* name;
    sindex_t cur_mod = 0;        // module name pos being listed (0 = global)
    sindex_t npos;               // current decl's name position
    const char* scope = NULL;    // restrict listing to this module (arg)

    cmask = 0;
    bmask = 0;
    smask = 0;
    // register the filter variables and types
    for (i = 0; i < argc; i++) {
	char typ = ' ';
	name = argv[i];
	if (name[0]=='?')      { typ='?'; name++; }
	else if (name[0]==':') { typ=':'; name++; }

	if (typ==':') {
	    const tstr_t sname = { (char*)name, strlen(name) };
	    int s;
	    // Its own mask, not a filt[] entry. filt[] is keyed on DECLARATION
	    // index and matched against the memory operand of a load or store; a
	    // state number is neither, and the old code passed an uninitialised
	    // `ix` to lookup_filter to find out. Nothing then tested the entry
	    // against a rule, so `/list :green` listed the whole program.
	    if ((s = lookup_state(st, &sname)) >= 0) {
		if (s < 32)             // the mask is 32 wide; higher states cannot be asked for
		    smask |= (1u << s);
	    }
	}
	else if ((typ == ' ') && (find_module(st, name) != BAD_INDEX)) {
	    scope = name;   // restrict listing to this module's members
	}
	else {
	    const tstr_t sname = { (char*)name, strlen(name) };
	    if ((ix = csp_lookup_decl(st, &sname)) != BAD_INDEX) {
		if ((f = lookup_filter(ix, (typ == '?'), filt, nf)) < 0) {
		    if (nf >= MAX_FILTER) goto match;
		    if (typ == '?') cmask |= (1 << nf);
		    else if (typ == ' ') bmask |= (1 << nf);
		    filt[nf].typ = typ;
		    filt[nf++].ix = ix;
		}
	    }
	}
    }

match:
    // list declarations that match the filter. Iterate ALL decls (do not stop
    // at the first DECL_END -- module ends and the terminator are ENDs too).
    // Each line is tagged [ROM]/[RAM] by segment; module members are shown with
    // a Mod. prefix. scope != NULL restricts to that module's members.
    for (i = 0; i < st->ps.nd; i++) {
	index_t ix = MAKE_INDEX(0, i);
	csp_decl_t d;
	int seg = decl_seg(st, i);
	// A param that has been re-declared lists ONCE, as the override. Its
	// original says what the program shipped with, which is no longer what
	// it runs with -- and both lines pasted back would be one declaration
	// and one setting of it, i.e. the same thing twice.
	csp_load_decl(st, i, &d);
	if (csp_param_shadow(st, i) != BAD_INDEX)
	    continue;
	// The override itself is tagged P: it lives in RAM (or eeprom, once
	// saved) but what matters about it is that it PATCHES a declaration
	// further up -- usually one baked into flash, which cannot be edited.
	if (csp_param_target(st, i) != BAD_INDEX)
	    seg = 'P';
	// S last, because a setting is applied last: csp_rt_start lays the store
	// over the declarations AFTER the patch overrides. Without this the line
	// prints the source's pin or period with no hint that neither is what the
	// unit is running -- /state has the live value, /list did not say to look.
	if (csp_settings_covers(st, i))
	    seg = 'S';
	// The built-in Sys namespace and its instance are runtime machinery, the
	// same as the implicit State below: a listing is meant to paste back as
	// source, and re-declaring a built-in would collide with the one the
	// runtime makes itself. `sys_skip` counts the module's members and its
	// #end past as well. Their VALUES are /state's business, and the fields
	// are documented rather than listed.
	if ((st->sys_mod != BAD_INDEX) && (i == (int)INDEX(st->sys_mod))) {
	    sys_skip = decl(st, i, md_n) + 1;   // members + the #end
	    continue;
	}
	if (sys_skip > 0) {
	    sys_skip--;
	    continue;
	}
	if ((st->sys_obj != BAD_INDEX) && (i == (int)INDEX(st->sys_obj)))
	    continue;
	if (csp_decl_get_type(&d) == DECL_MODULE) {
	    cur_mod = csp_decl_get_name(&d);
	    mod_decl = i;
	    // Held back, not printed. A module whose members and rules were all
	    // filtered out contributes nothing, and an empty `#module M` / `#end`
	    // pair is scaffolding around a hole. mod_flush puts it out the moment
	    // something inside it does print -- from here for members, through
	    // ctx.flush for rules -- so a listing that shows the block is still the
	    // complete, pasteable form.
	    if (!scope || csp_str_eq(st, cur_mod, scope, strlen(scope))) {
		mp.st_name = cur_mod;
		mp.seg     = seg;
		mp.pending = 1;
		if (!nf && !scope && !smask)  // unfiltered: faithful, so print now
		    mod_flush(st, &mp);
	    }
	    continue;
	}
	if (csp_decl_get_type(&d) == DECL_END) {         // module end or top-level terminator
	    if (cur_mod) {
		if (!scope || csp_str_eq(st, cur_mod, scope, strlen(scope))) {
		    // The module's RULES, before its #end -- that is where they
		    // are in the source, and a listing that puts them after the
		    // block (prefixed "Mod: ") is not source at all. The body is
		    // the instructions between the module's OP_ENTER and its
		    // OP_LEAVE; e.num is how many.
		    // Ask whether there IS an OP_ENTER, rather than whether ent
		    // is non-zero. 0 is a perfectly good entry point -- the
		    // first module in a program puts its OP_ENTER at
		    // instruction 0 -- and testing for it dropped every rule
		    // out of every module that happened to be first.
		    //
		    // A body-less module (csp_sys_module builds one: a namespace
		    // has no rules, so it emits no ENTER/LEAVE at all) leaves
		    // ent at 0 too. The opcode tells the two apart, and it is
		    // self-validating: whatever instruction 0 holds, if it is
		    // not an ENTER there is no body to walk.
		    index_t ent = decl(st, mod_decl, md_ent);
		    int body_n  = (csp_iop(st, ent) == OP_ENTER)
			          ? instr(st, ent, e_num) : 0;
		    ctx.filt = filt; ctx.nf = nf;
		    ctx.cmask = cmask; ctx.bmask = bmask; ctx.smask = smask;
		    ctx.scope = NULL;    // inside the block: no further narrowing
		    ctx.flush = mod_flush; ctx.flush_arg = &mp;
		    list_rules(st, &ctx, ent + 1, ent + 1 + body_n, 1, 0);
		    // `#end` only if the wrapper went out: still pending means the
		    // whole module was filtered away. Unfiltered it was flushed at
		    // the `#module`, so an empty module still lists as a block.
		    if (!mp.pending) {
			list_column(0, seg, 0);
			print_decl(DECL_END);
			list_eol();
		    }
		    mp.pending = 0;
		}
		cur_mod = 0;
		mod_decl = 0;
	    }
	    continue;
	}
	if (scope) {
	    if (!(cur_mod && csp_str_eq(st, cur_mod, scope, strlen(scope))))
		continue;                // only this module's members
	}
	// The implicit State variable -- the global one and the per-object copy
	// inside every module -- is runtime machinery, not something the user
	// wrote. A source listing that shows it cannot be pasted back: the
	// declaration would collide with the one the runtime makes itself. Its
	// VALUE is /state's business, which is where to look for it.
	if (state_is_state_var(st, i))
	    continue;
	
	npos = csp_decl_get_name(&d); // decl(st, i, name);
	// A #local has NO name here on purpose -- it lives in the define buffer
	// until #end and lists as $N -- so the nameless skip below would drop
	// its declaration line entirely.
	// A #route has no name of its own either -- what it says is two OTHER
	// names -- so it needs the same exemption a #local does, or it vanishes
	// from the listing and a program copied off a board comes home with its
	// routing gone.
	if ((csp_decl_get_type(&d) != DECL_ROUTE) &&
	    !csp_is_local(st, MAKE_INDEX(0, i)) &&
	    ((npos == 0) || (csp_str_len(st, npos) == 0)))
	    continue;                // no / empty name
	if (nf && !is_fvar(ix, 2, filt, nf))
	    continue;
	mod_flush(st, &mp);        // this member is printing: the wrapper first
	list_column(0, seg, 0);
	if (cur_mod) {
	    csp_print_blank(); csp_print_blank();
	}
	switch (csp_decl_get_type(&d)) {
	case DECL_STATES: {
	    // One block, up to CSP_STATES_PER_DECL names, listed as the single
	    // `#states a b c` line it was written as. print_decl_and_name would
	    // show only the first -- `npos` above is slot 0, which is DECL_COMMON's
	    // name and therefore just the block's first state.
	    // csp_decl_t sb; csp_load_decl(st, i, &sb);
	    int k, shown = 0;
	    // INIT/NORMAL/FAILSAFE are runtime machinery, like the implicit State
	    // variable filtered above: a listing that shows them cannot be pasted
	    // back, because the runtime declares them itself. They occupy the
	    // first block, so a block with nothing above FAILSAFE prints nothing.
	    for (k = 0; k < CSP_STATES_PER_DECL; k++) {
		sindex_t np = (sindex_t)csp_states_slot(st, i, (index_t)k);
		if (np == 0)
		    continue;
		if (lookup_state_pos(st, np) <= STATE_FAILSAFE)
		    continue;
		if (!shown) { print_decl(csp_decl_get_type(&d)); shown = 1; }
		else csp_print_blank();
		csp_print_str_at(st, np);
	    }
	    if (shown)
		list_eol();
	    break;
	}
	case DECL_VARIABLE: {
	    // `A[3]` lists with its length back on, or it pastes back a scalar
	    // and the elements above it are gone. The tail elements themselves
	    // are skipped further up -- they are declarations, not source lines.
	    uint16_t alen = csp_array_len(st, i);
	    // A #local lists as `#local`, and its FORMULA lists as the rule it
	    // compiled to -- which is where the formula actually lives. Printing
	    // `#variable` would paste back a variable, and the rule below would
	    // then be a plain assignment: same values, one cycle later at every
	    // step of a chain.
	    if (csp_decl_get_local(&d)) {
		csp_print_char('#');
		csp_print_rostr(ros_local);
		csp_print_blank();
		// A #local ... in keeps its name: the instance binds it by that
		// name. A formula #local has none -- $N, matching what the rules
		// below call it.
		if (npos)
		    list_name(st, cur_mod, npos);
		else {
		    csp_print_char('$');
		    csp_print_uint((uvalue_t)csp_local_number(st, (index_t)i));
		}
	    }
	    else
		print_decl_and_name(st, csp_decl_get_type(&d), cur_mod, npos);
	    if (alen > 1) {
		csp_print_char('[');
		csp_print_uint(alen);
		csp_print_char(']');
	    }
	    csp_print_char(':');
	    csp_print_uint(GET_RES(csp_decl_get_res(&d)));
	    csp_print_blank();
	    csp_print_rostr(csp_fmt_vtype(csp_decl_get_vt(&d)));
	    // A #local has no init value to show -- what defines it is its
	    // FORMULA, and that lists as the rule it compiled to, further down.
	    // Printing `= 0` here would be a lie: the 0 is just what the leaf
	    // starts at, and pasting it back would bind the local to the constant
	    // 0 and then refuse the real formula. See TODO: the listing should put
	    // the formula on this line and suppress that rule.
	    if (csp_decl_get_local(&d)) {
		if (npos && (csp_decl_get_dir(&d) & DIR_IN)) {   // #local ... in
		    csp_print_lit(" in");
		    if (csp_decl_get_dir(&d) == DIR_INOUT) {    // has a default
			csp_print_lit(" = ");
			list_value(st, csp_decl_get_vt(&d),
				   csp_decl_get_va_init(&d));
		    }
		}
		else if (npos && (csp_decl_get_dir(&d) == DIR_OUT)) {
		    // #local ... out: its formula goes on this line, where it
		    // was written, and its rule is left out of the rules below.
		    csp_print_lit(" out = ");
		    list_formula(st, (index_t)i);
		}
	    }
	    // list the declaration's init value, not the live state (like #constant
	    // below); reading a value here would touch leaf storage /list must not.
	    //
	    // The DIRECTION first, where it was written: `in` is what lets a
	    // message set it, and a module's `in`/`out` fields are its interface
	    // -- pasted back without them, both are gone.
	    else if (!csp_decl_get_bound(&d)) {
		switch (csp_decl_get_dir(&d)) {
		case DIR_IN:    csp_print_lit(" in"); break;
		case DIR_OUT:   csp_print_lit(" out"); break;
		case DIR_INOUT: csp_print_lit(" inout"); break;
		default: break;
		}
		csp_print_lit(" = ");
		list_value(st, csp_decl_get_vt(&d), csp_decl_get_va_init(&d));
	    }
	    else {
		// bind <buffer>[<lo>..<hi>] -- a bit-field view, so there is no
		// init value to show; without this the bind vanished from /list
		// and the output could not be pasted back.
		//
		// The endian goes before `bind`, where the parser wants it, and
		// for the same reason as on a #field: `big` picks MSB-first bit
		// numbering, so dropping it changes which bits the pasted
		// declaration views.
		if (csp_decl_get_ca_endian(&d) != E_NATIVE) {
		    csp_print_blank();
		    csp_print_rostr(csp_fmt_endian(csp_decl_get_ca_endian(&d)));
		}
		csp_print_lit(" bind ");
		csp_print_str_at(st, decl_name_pos(st, csp_decl_get_ca_id(&d)));
		csp_print_char('[');
		csp_print_uint(csp_decl_get_ca_bit(&d));
		csp_print_lit("..");
		csp_print_uint(csp_decl_get_ca_bit(&d) + csp_decl_get_ca_len(&d));
		csp_print_char(']');
	    }
	    list_eol();
	    break;
	}
	case DECL_CONSTANT: {
	    // An array of constants lists as `#constant CT[3]:32 = { a, b, c }`.
	    // Each element is its own declaration holding its own value, so the
	    // list is rebuilt by walking them -- and the head alone would paste
	    // back as a scalar with the other elements gone.
	    uint16_t alen = csp_array_len(st, i);
	    // A #param is a DECL_CONSTANT with `local` set and has to list back
	    // as `#param` -- pasted back as `#constant` it would fold, and every
	    // rule reading it would bake in whatever the value happened to be.
	    if (csp_decl_get_local(&d)) {
		csp_print_char('#');
		csp_print_rostr(ros_param);
		csp_print_blank();
		list_name(st, cur_mod, npos);
	    }
	    else
		print_decl_and_name(st, csp_decl_get_type(&d), cur_mod, npos);
	    if (alen > 1) {
		csp_print_char('[');
		csp_print_uint(alen);
		csp_print_char(']');
	    }
	    csp_print_char(':');
	    csp_print_uint(GET_RES(csp_decl_get_res(&d)));
	    csp_print_blank();
	    csp_print_rostr(csp_fmt_vtype(decl(st,i,vt)));
	    csp_print_lit(" = ");
	    if (alen > 1) {
		uint16_t e;
		csp_print_lit("{ ");
		for (e = 0; e < alen; e++) {
		    if (e) csp_print_lit(", ");
		    list_value(st, decl(st,i,vt), decl(st, i+e, cn_init));
		}
		csp_print_lit(" }");
	    }
	    else
		list_value(st, decl(st,i,vt), decl(st, i, cn_init));
	    list_eol();
	    break;
	}
	case DECL_OBJECT:
	    csp_print_char('#');
	    csp_print_str_at(st, decl_name_pos(st, decl(st, i, mq_mx)));
	    csp_print_blank();
	    csp_print_str_at(st, npos);
	    list_bindings(st, decl(st, i, mq_m));
	    list_eol();
	    break;
	case DECL_TIMER:
	    print_decl_and_name(st, csp_decl_get_type(&d), cur_mod, npos);
	    csp_print_blank();
	    csp_print_uint(decl(st, i, tm_period));
	    // `= 1` is part of the declaration, not decoration: it is what starts
	    // the timer at boot. Dropped from the listing, a program copied back
	    // out of a board came home with a timer that never runs.
	    if (decl(st, i, tm_init))
		csp_print_lit(" = 1");
	    list_eol();
	    break;
	case DECL_DIGITAL:
	    print_decl_and_name(st, csp_decl_get_type(&d), cur_mod, npos);
	    list_array_len(st, i);
	    csp_print_blank();
	    csp_print_rostr(csp_fmt_pindir(decl(st,i,dir)));
	    if (csp_decl_get_di_pullup(&d)) {
		csp_print_blank();		
		csp_print_rostr(ros_pullup);
	    }
	    else if (csp_decl_get_di_pulldown(&d)) {
		csp_print_blank();
		csp_print_rostr(ros_pulldown);
	    }
	    if (csp_decl_get_di_invert(&d)) {
		csp_print_blank();
		csp_print_rostr(ros_invert);
	    }
	    // The interrupt trigger, with the other options and in the order
	    // they are read back in. Dropped from the listing, a program copied
	    // out of a board comes home with its interrupts gone -- the same
	    // failure a timer's `= 1` used to have.
	    if (csp_decl_get_di_irq(&d) != IRQ_NONE) {
		if (csp_decl_get_di_soft(&d)) {
		    csp_print_blank();
		    csp_print_rostr(ros_soft);
		}
		csp_print_blank();
		csp_print_rostr(fmt_trigger((trigger_t)csp_decl_get_di_irq(&d)));
	    }
	    csp_print_blank();  // port:pin (needed to mod/rewire)
	    list_pin_spec(st, i, 1);
	    list_eol();
	    break;
	case DECL_ANALOG:
	    print_decl_and_name(st, csp_decl_get_type(&d), cur_mod, npos);
	    list_array_len(st, i);
	    csp_print_char(':');              // :width (res stored as bits-1)
	    csp_print_uint(GET_RES(csp_decl_get_res(&d)));
	    csp_print_blank();
	    csp_print_rostr(csp_fmt_pindir(csp_decl_get_dir(&d)));
	    // The type, whenever it is not the default. An #analog is UNSIGNED
	    // unless it says otherwise, so leaving `integer` out of the listing
	    // is not a cosmetic omission: the line pastes back as an unsigned
	    // one and a centred reading loses its sign.
	    if (CSP_MASK(csp_decl_get_vt(&d),TYPE_BITS) != V_UNSIGNED) {
		csp_print_blank();
		csp_print_rostr(csp_fmt_vtype(csp_decl_get_vt(&d)));
	    }
	    if (csp_decl_get_an_pwm(&d)) {
		csp_print_blank();
		csp_print_rostr(ros_pwm);
	    }
	    if (csp_decl_get_an_irq(&d) != IRQ_NONE) {
		if (csp_decl_get_an_soft(&d)) {
		    csp_print_blank();
		    csp_print_rostr(ros_soft);
		}
		csp_print_blank();
		csp_print_rostr(fmt_trigger((trigger_t)csp_decl_get_an_irq(&d)));
	    }
	    csp_print_blank();              // port:pin
	    list_pin_spec(st, i, 0);
	    list_eol();
	    break;
	case DECL_BUFFER:
	    // #buffer <name>:<size> <dir> [can 0x<id>]. Size is BYTES (bf.nbytes)
	    // -- see csp_parse_buffer.
	    print_decl_and_name(st, csp_decl_get_type(&d), cur_mod, npos);
	    csp_print_char(':');
	    csp_print_uint(csp_decl_get_bf_nbytes(&d));
	    if (decl(st,i,dir)) {
		csp_print_blank();
		csp_print_rostr(csp_fmt_pindir(csp_decl_get_dir(&d)));
	    }
	    // The transport, spelled the way it was typed -- these lines have to
	    // be RE-ENTERABLE, which is what /list is for. The endpoint lives in
	    // a constant (two, for UDP: address then port), packed as
	    // transport_t in csp.h describes.
	    {
		uint32_t ep = (uint32_t)decl(st, csp_decl_get_bf_id(&d), cn_init).i;
		switch (decl(st, i, bf_transport)) {
		case TR_CAN:
		    csp_print_lit(" can ");  // csp_print_hex emits the 0x itself
		    list_ep(st, ep, 1);
		    break;
		case TR_I2C:
		    csp_print_lit(" i2c ");
		    csp_print_uint(TR_I2C_BUS(ep));
		    csp_print_blank();
		    csp_print_hex(TR_I2C_ADDR(ep));
		    csp_print_blank();
		    csp_print_hex(TR_I2C_REG(ep));
		    break;
		case TR_SPI:
		    csp_print_lit(" spi ");
		    csp_print_uint(TR_SPI_BUS(ep));
		    csp_print_blank();
		    csp_print_uint(TR_SPI_PORT(ep));
		    csp_print_char(':');
		    csp_print_uint(TR_SPI_PIN(ep));
		    csp_print_blank();
		    csp_print_hex(TR_SPI_CMD(ep));
		    break;
		case TR_TCP:
		case TR_UDP:
		    // Port first, address after and only when there is one --
		    // exactly the grammar, so the line goes back in as it came
		    // out. A listener with no filter has address 0 and prints
		    // none; `0.0.0.0` means the same thing and comes back as the
		    // shorter form.
		    //
		    // DOTTED QUAD, not hex. This is the one place the runtime
		    // knows a 32-bit constant is an address, which is the whole
		    // reason `1.2.3.4` is a literal rather than a string: it
		    // reads back the way it was written.
		    // Two branches, not a conditional: csp_print_lit declares a
		    // static array for the literal, so it has to see one.
		    if (csp_decl_get_bf_transport(&d) == TR_TCP)
			csp_print_lit(" tcp ");
		    else
			csp_print_lit(" udp ");
		    list_ep(st, (uint32_t)decl(st, csp_decl_get_bf_id(&d) + 1,
					       cn_init).u, 0);
		    if (ep != 0) {
			csp_print_blank();
			csp_print_ipv4(ep);
		    }
		    break;
		case TR_UART:
		    // Unit, then the baud only when the program named one --
		    // exactly the grammar, so the line goes back in.
		    csp_print_lit(" uart ");
		    csp_print_uint(TR_UART_UNIT(ep));
		    if (TR_UART_BAUD(ep) != 0) {
			csp_print_blank();
			csp_print_uint(TR_UART_BAUD(ep));
		    }
		    break;
		case TR_CONSOLE:
		    // No endpoint to print: there is one serial port and one
		    // interpreter, so the keyword is the whole declaration.
		    csp_print_lit(" console");
		    break;
		case TR_REPL:
		    csp_print_lit(" repl");
		    break;
		case TR_SMS:
		    // The NAME of the list, as written: the endpoint is that
		    // #param's declaration.
		    csp_print_lit(" sms ");
		    csp_print_str_at(st, decl_name_pos(st, TR_SMS_OWNERS(ep)));
		    if (TR_SMS_HAS_PIN(ep)) {
			csp_print_blank();
			csp_print_str_at(st, decl_name_pos(st, TR_SMS_PIN(ep)));
		    }
		    break;
		case TR_ONEWIRE:
		    // The pin, then the NAME of the #param holding the id: the
		    // constant after the pin is that declaration.
		    csp_print_lit(" onewire ");
		    csp_print_uint(TR_OW_PORT(ep));
		    csp_print_char(':');
		    csp_print_uint(TR_OW_PIN(ep));
		    csp_print_blank();
		    csp_print_str_at(st, decl_name_pos(st,
			(index_t)decl(st, csp_decl_get_bf_id(&d) + 1, cn_init).i));
		    break;
		default:
		    break;
		}
	    }
	    list_eol();
	    break;
	case DECL_ROUTE: {
	    // Two names and nothing else -- exactly the grammar, so the line
	    // goes back in as it came out.
	    csp_print_lit("#route ");
	    csp_print_str_at(st, decl_name_pos(st, MAKE_INDEX(0, csp_decl_get_rt_src(&d))));
	    csp_print_blank();
	    csp_print_str_at(st, decl_name_pos(st, MAKE_INDEX(0, csp_decl_get_rt_dst(&d))));
	    list_eol();
	    break;
	}
	case DECL_FIELD:
	    // #field <name>:<width> <dir> <type> <frame>[<lo>..<hi>].ca.id is the
	    // #buffer decl the field is a view into, so the frame is named, not
	    // repeated as a raw id.
	    print_decl_and_name(st, csp_decl_get_type(&d), cur_mod, npos);
	    csp_print_char(':');
	    csp_print_uint(csp_decl_get_ca_len(&d)+1);
	    // Only a REAL direction. A field over a plain RAM buffer has none, and
	    // csp_fmt_pindir(0) spells that "none" -- which is not a word the
	    // parser knows, so the listing did not paste back at all. #buffer above
	    // already guards its own direction the same way.
	    if (csp_decl_get_dir(&d)) {
		csp_print_blank();
		csp_print_rostr(csp_fmt_pindir(csp_decl_get_dir(&d)));
	    }
	    csp_print_blank();
	    csp_print_rostr(csp_fmt_vtype(csp_decl_get_vt(&d)));
	    // ENDIAN, and it is not cosmetic: `big` selects MSB-first bit
	    // numbering, so `big F[9]` and `F[9]` name DIFFERENT physical bits.
	    // Left out, two fields that read different bits listed identically,
	    // and the listing pasted back as the wrong one.
	    if (csp_decl_get_ca_endian(&d) != E_NATIVE) {
		csp_print_blank();
		csp_print_rostr(csp_fmt_endian(csp_decl_get_ca_endian(&d)));
	    }
	    csp_print_blank();
	    csp_print_str_at(st, decl_name_pos(st, csp_decl_get_ca_id(&d)));
	    csp_print_char('[');
	    csp_print_uint(csp_decl_get_ca_bit(&d));
	    csp_print_lit("..");
	    csp_print_uint(csp_decl_get_ca_bit(&d) + csp_decl_get_ca_len(&d));
	    csp_print_char(']');
	    list_eol();
	    break;
	default:
	    list_eol();
	    break;
	}
    }

    // Rules at the top level. A module's rules are NOT listed here -- they were
    // emitted inside their own `#module ... #end` block above, which is the only
    // arrangement that can be pasted back as source. The walk still counts them,
    // so rule numbers stay absolute and agree with #disable.
    ctx.filt = filt; ctx.nf = nf;
    ctx.cmask = cmask; ctx.bmask = bmask; ctx.scope = scope; ctx.smask = smask;
    ctx.flush = NULL; ctx.flush_arg = NULL;   // top level: no wrapper to hold back
    list_rules(st, &ctx, 0, (int)st->ps.nn, 0, 1);
    st->list_nstate = 0;
    return CSP_CMD_OK;
}

// --- /state rendering ------------------------------------------------------
// Fixed columns: NAME  DIR  KIND  PIN  = VALUE. Only committed (DIN) values are
// shown -- the DOUT shadow is an internal half of the transaction model, not
// something a user reading their program's state should have to decode.
// The DIR column doubles as the timer's running/stopped, and the PIN column as
// its period/remaining -- a timer has neither a direction nor a pin, so it costs
// no extra columns.
#define STATE_W_NAME 13
#define STATE_W_DIR   8
#define STATE_W_KIND  9
#define STATE_W_PIN   8

// Pad a column whose contents were printed by something other than
// csp_print_just -- a name walked out of the string table, a port/pin pair.
// The column helpers themselves are csp_print_just / csp_print_rojust.
static void state_pad(int printed, int w)
{
    while (printed++ < w) csp_print_blank();
}

static int state_udigits(uvalue_t v)
{
    int n = 1;
    while (v >= 10) { v /= 10; n++; }
    return n;
}

// Object-qualified name, as the state dump writes it: "p0.State", or the bare
// name for a global. An array's element is its head's name and subscript,
// head included -- Red[0], Red[1] -- as /list and /dump state name them; elem
// is the subscript, -1 for a declaration that is no array.
static void state_name(csp_rt_t* st, index_t ix, int elem)
{
    // OBJ(ix) is a one-bit selector; the object number comes from the context
    // the caller bound (csp_ctx_set), exactly as it does at runtime.
    int m = OBJ(ix) ? st->cur : 0;
    int n = 0;
    if (m != 0) {
	index_t ox = csp_object_decl(st, m);
	csp_print_str_at(st, decl_name_pos(st, ox));
	csp_print_char('.');
	n = decl_name_len(st, ox) + 1;
    }
    if (elem > 0)
	ix -= (index_t)elem;    // the head's name; the selector rides along
    csp_print_str_at(st, decl_name_pos(st, ix));
    n += decl_name_len(st, ix);
    if (elem >= 0) {
	csp_print_char('[');
	n += 2 + csp_print_uint((uvalue_t)elem);
	csp_print_char(']');
    }
    state_pad(n, STATE_W_NAME);
}

// Print the declared state numbered `v`; 0 if no state has that number.
static int state_print_state(csp_rt_t* st, ivalue_t v)
{
    sindex_t np = state_name_pos(st, (int)v);
    if (np == 0)
	return 0;
    csp_print_str_at(st, np);
    return 1;
}

// One leaf row. ix is the object-qualified leaf, di its declaration index.
// A #local gets NONE: /state shows the machine's state, and a
// local is a formula recomputed from that state every cycle -- listing it is
// listing an intermediate result. csp.h's DECL_HEADER note has always said a
// local "never reaches /state"; until now it did, under a name nothing outside
// the module is even allowed to use.
NOINLINE static void state_row(csp_rt_t* st, index_t ix, int di, int elem)
{
    decl_t t = decl(st, di, type);
    int is_state;

    if (csp_is_local(st, MAKE_INDEX(0, di)))
	return;

    state_name(st, ix, elem);

    if (t == DECL_TIMER) {
	value_t* v = csp_dio_slot(st, ix, DIN);
	uint32_t left = 0;
	if (v->t.running) {
	    // t0 lives in the slot right after the timer
	    index_t tx = ix + 1;   // same object: the selector rides along
	    uint32_t dt = csp_time_ms() - csp_dio_slot(st, tx, DIN)->u;
	    left = (dt >= v->t.period) ? 0 : (v->t.period - dt);
	}
	if (v->t.running)
	    csp_print_rojust(ros_running, LJUST, STATE_W_DIR);
	else
	    csp_print_rojust(ros_stopped, LJUST, STATE_W_DIR);
	// csp_print_just(v->t.running ? "running" : "stopped", LJUST, STATE_W_DIR);
	csp_print_rojust(ros_timer, LJUST, STATE_W_KIND);
	csp_print_uint(v->t.period);          // period/remaining, in the pin column
	if (v->t.running) {
	    csp_print_char('/');
	    csp_print_uint(left);
	}
	if (v->t.fired)
	    csp_print_lit("  FIRED");
	list_eol();
	return;
    }

    // A buffer is not a pin. Falling through to the digital/analog branch read
    // port/pin/dir off a union arm that holds a heap offset and a transport, so
    // /state printed "analog 13:68" -- a pin pair assembled out of the frame's
    // own bytes. What a buffer HAS is a direction, a transport id and a length,
    // so those are what the columns carry: id/dlc where a timer shows
    // period/remaining, and the bytes themselves as the value.
    if ((t == DECL_BUFFER) || (t == DECL_FIELD)) {
	// csp_leaf_buf is the view lookup and the buf field in one -- the view
	// itself was wanted for nothing else here.
	csp_buf_t*  b  = &st->buf[csp_leaf_buf(st, ix)];
	int n = 0;
	// Direction belongs to the BUFFER: a field is a window into it and cannot
	// be read one way while the frame goes the other.
	csp_print_rojust(csp_fmt_pindir(csp_buf_get_dir(b)), LJUST, STATE_W_DIR);
	csp_print_rojust((t == DECL_BUFFER) ? ros_buffer : ros_field,
			 LJUST, STATE_W_KIND);
	if (t == DECL_FIELD) {
	    // The bit window, named the same way /list writes it. The parent frame
	    // is not repeated -- /list has it, and the column is 8 wide.
	    index_t lo = decl(st, di, ca_bit);
	    index_t hi = lo + decl(st, di, ca_len);
	    csp_print_char('[');
	    csp_print_uint(lo);
	    csp_print_lit("..");
	    csp_print_uint(hi);
	    csp_print_char(']');
	    n = 4 + state_udigits(lo) + state_udigits(hi);
	}
	else if (csp_buf_get_transport(b) != TR_NONE) {
	    // WHO, then how many bytes last moved. "Who" is whatever identifies
	    // the far end on that bus -- a frame id, a device address, a chip
	    // select, a port -- and the full endpoint is in /list rather than
	    // repeated here, where the column is eight wide.
	    //
	    // The dlc half is the part that CHANGES: a short frame, a truncated
	    // datagram or a failed transfer all show up as a length that is not
	    // the declared size.
	    switch (csp_buf_get_transport(b)) {
	    case TR_I2C:
		n = csp_print_hex(TR_I2C_ADDR(csp_buf_get_xref(b)));
		break;
	    case TR_SPI:
		n  = csp_print_uint(TR_SPI_PORT(csp_buf_get_xref(b)));
		csp_print_char(':');
		n += 1 + csp_print_uint(TR_SPI_PIN(csp_buf_get_xref(b)));
		break;
	    case TR_UDP:
		n = csp_print_uint(csp_buf_get_port(b));
		break;
	    default:
		n = csp_print_hex(csp_buf_get_xref(b));
		break;
	    }
	    csp_print_char('/');
	    csp_print_uint(csp_buf_get_dlc(b));
	    n += 1 + state_udigits(csp_buf_get_dlc(b));
	}
	state_pad(n, STATE_W_PIN);
	csp_print_lit("= ");
	if (t == DECL_FIELD)
	    csp_print_value(st, decl(st, di, vt), csp_value(st, ix));
	else {
	    // The frame itself, byte by byte. A buffer has no scalar value to
	    // print: csp_value would hand back the first sizeof(value_t) bytes and
	    // call it a number, which is how Tx and TxSeq came to show the same
	    // thing. Committed side (DIN), like every other row.
	    const uint8_t* p = st->heap[DIN] + csp_buf_get_hp(b);
	    uint16_t k;
	    for (k = 0; k < csp_buf_get_nbytes(b); k++) {
		if (k) csp_print_blank();
		csp_print_hex2(p[k]);
	    }
	    // Pending traffic, in the same place a timer says FIRED: RX means a
	    // frame landed this cycle, TX that one goes out at the end of it.
	    if (csp_buf_get_flags(b) & BUF_F_RX)
		csp_print_lit("  RX");
	    if (csp_buf_get_flags(b) & (BUF_F_DIRTY|BUF_F_TX))
		csp_print_lit("  TX");
	    // The endpoint refused the buffer -- today a UDP port another
	    // process already holds. Without this there is nothing to tell
	    // "nobody is sending" from "this program never listened", and the
	    // one stderr line that says so goes by in the banner.
	    if (csp_buf_get_flags(b) & BUF_F_DEAD)
		csp_print_lit("  DEAD");
	}
	list_eol();
	return;
    }

    is_state = state_is_state_var(st, di);
    // A #param prints like a variable: it has no pin, no direction, and its slot
    // holds a plain value. Falling through to the device branch read that value
    // as a dvalue_t and printed a port and a pin out of the number itself.
    if ((t == DECL_VARIABLE) || (t == DECL_CONSTANT)) {
	csp_print_just(NULL, LJUST, STATE_W_DIR);
	if (is_state)
	    csp_print_rojust(ros_state, LJUST, STATE_W_KIND);
	else
	    csp_print_rojust((t == DECL_CONSTANT) ? ros_param : ros_var,
			     LJUST, STATE_W_KIND);
	csp_print_just(NULL, LJUST, STATE_W_PIN);
    }
    else {   // digital / analog
	// port/pin/dir live in the VALUE slot, not the declaration: an object's
	// init list (P.pin=0, P.pin=1,...) writes them per instance, so reading
	// the decl would print the template's pin for every object.
	value_t* v = csp_dio_slot(st, ix, DIN);
	int port, pin, dir;
	if (t == DECL_DIGITAL) {
	    port = value_get_d_port(v);
	    pin = value_get_d_pin(v);
	    dir = value_get_d_dir(v);
	}
	else {
	    port = value_get_a_port(v);
	    pin = value_get_a_pin(v);
	    dir = value_get_a_dir(v);
	}
	csp_print_rojust(csp_fmt_pindir(dir), LJUST, STATE_W_DIR);
	if (t == DECL_DIGITAL)
	    csp_print_rojust(ros_digital, LJUST, STATE_W_KIND);
	else
	    csp_print_rojust(ros_analog, LJUST, STATE_W_KIND);
	csp_print_uint(port); csp_print_char(':'); csp_print_uint(pin);
	state_pad(state_udigits(port) + 1 + state_udigits(pin), STATE_W_PIN);
    }
    csp_print_lit("= ");
    if (!is_state || !state_print_state(st, csp_value(st, ix).i))
	csp_print_value(st, decl(st,di,vt), csp_value(st, ix));
    // The interrupt trigger, and WHETHER THE BOARD ARMED IT. A source the silicon refused
    // -- a pin with no interrupt, a channel already taken, a level trigger on a
    // part that has only edges -- is silent forever, and silence is exactly what
    // a working source looks like between edges. `!` says it is not armed, the
    // same mark /list uses for a rule that is switched off.
    {
	trigger_t trig = (t == DECL_DIGITAL) ? (trigger_t)decl(st, di, di_irq)
	    : (t == DECL_ANALOG) ? (trigger_t)decl(st, di, an_irq) : IRQ_NONE;
	if (trig != IRQ_NONE) {
	    int slot = csp_event_slot(st, ix);
	    value_t* v = csp_dio_slot(st, ix, DIN);
	    csp_print_lit("  ");
	    csp_print_rostr(fmt_trigger(trig));
	    // WHICH KIND OF SOURCE THIS IS, because all three look the same
	    // between edges and only one of them cannot miss a short pulse:
	    //
	    //   (nothing)  the silicon arms it -- an edge is caught between
	    //              cycles and cannot be lost
	    //   ~          software: the level is compared each cycle, so a
	    //              pulse shorter than a cycle is not seen
	    //   !          armed by neither, and will never fire
	    if (slot < 0)
		csp_print_char('!');
	    else if (st->irq_sw & ((uint32_t)1 << slot)) {
		csp_print_char('~');
		// The pin did not ask for sampling and got it anyway: the board
		// cannot arm this one, so a pulse shorter than a cycle is lost.
		// `soft` in the declaration says that is acceptable and drops
		// the mark -- which is the whole point of the word.
		if (!((t == DECL_DIGITAL) ? decl(st, di, di_soft)
					  : decl(st, di, an_soft)))
		    csp_print_char('!');
	    }
	    else if (!(st->irq_hw & ((uint32_t)1 << slot)))
		csp_print_char('!');
	    if ((t == DECL_DIGITAL) ? value_get_d_fired(v) :
		value_get_a_fired(v))
		csp_print_lit("  FIRED");
	}
    }
    list_eol();
}

#endif /* CSP_HAVE_LISTING */
#endif /* !CSP_REXEC_SLIM */

typedef enum {
    F_NONE     = 0x0000,
    F_IN       = DIR_IN,  // 0x01
    F_OUT      = DIR_OUT, // 0x02,
    F_VARIABLE = 0x0010,
    F_CONSTANT = 0x0020, 
    F_DIGITAL  = 0x0040,
    F_ANALOG   = 0x0080,
    F_TIMER    = 0x0100,
    F_BUFFER   = 0x0200,
    F_FIELD      = 0x0400,
    F_ANY_CAT  = 0x8000,
    F_ALL      = 0xffff,
} filter_flag_t;

#if !defined(CSP_REXEC_SLIM)
#if defined(CSP_HAVE_LISTING)

typedef struct {
    rostring_t key;
    filter_flag_t flags;
} filt_entry_t;

const filt_entry_t filt_table[] RODATA = {
    { ros_all,       F_ALL },
    { ros_timer,     F_TIMER|F_ANY_CAT },
    { ros_timers,    F_TIMER|F_ANY_CAT },
    { ros_var,       F_VARIABLE|F_ANY_CAT },
    { ros_variable,  F_VARIABLE|F_ANY_CAT },
    { ros_variables, F_VARIABLE|F_ANY_CAT },
    { ros_digital,   F_DIGITAL|F_ANY_CAT },
    { ros_analog,    F_ANALOG|F_ANY_CAT },
    { ros_buffer,    F_BUFFER|F_ANY_CAT },
    { ros_field,     F_FIELD|F_ANY_CAT },
    { ros_input,     F_IN|F_DIGITAL|F_ANALOG|F_BUFFER|F_ANY_CAT },
    { ros_in,        F_IN|F_DIGITAL|F_ANALOG|F_BUFFER|F_ANY_CAT },
    { ros_output,    F_OUT|F_DIGITAL|F_ANALOG|F_BUFFER|F_ANY_CAT },
    { ros_out,       F_OUT|F_DIGITAL|F_ANALOG|F_BUFFER|F_ANY_CAT },
    { ros_undefined, 0 }
};

// A declaration's rows: one, or one per element of an array headed by it.
// The elements after the head have no name of their own (cont), so the
// filters never pass them; they come with their head.
static void state_rows(csp_rt_t* st, index_t obj, int di)
{
    uint16_t alen = csp_array_len(st, di);
    uint16_t k;

    if (alen <= 1) {
	state_row(st, MAKE_INDEX(obj, di), di, -1);
	return;
    }
    for (k = 0; k < alen; k++)
	state_row(st, MAKE_INDEX(obj, di + k), di + k, (int)k);
}

#endif /* CSP_HAVE_LISTING */
#endif /* !CSP_REXEC_SLIM */
// Does declaration `di` pass the /state filters? Shared by the global and the
// per-object pass. A named filter matches on the DECLARATION, so `/state State`
// shows the global State and every object's State alike.
static int state_want(csp_rt_t* st, int i,
		      uint16_t f_flags, const index_t* named, int nnamed)
{
    decl_t t = decl(st, i, type);
    uint16_t f_io;
    
    // A #param is a DECL_CONSTANT with `local` set, and it belongs here: its
    // whole point is that the value can differ from what the source says, which
    // is exactly what /state is for. A plain constant still does not -- its
    // value is in the listing and nowhere else.
    if ((t != DECL_VARIABLE) &&
	(t != DECL_DIGITAL) &&
	(t != DECL_ANALOG) &&
	(t != DECL_BUFFER) &&
	(t != DECL_FIELD) &&	
	(t != DECL_TIMER) &&
	!((t == DECL_CONSTANT) && decl(st, i, local)))
	return 0;
    if (decl_name_empty(st, MAKE_INDEX(0, i)))
	return 0;
    // The mirror image of the listing: a param override has a slot of its own,
    // but nothing reads it -- csp_rt_start copies the value into the param it
    // sets, and THAT is the row with the live value.
    if (csp_param_target(st, i) != BAD_INDEX)
	return 0;
    if (nnamed) {
	int k;
	for (k = 0; k < nnamed; k++)
	    if (INDEX(named[k]) == (index_t)i)
		return 1;
	return 0;
    }
    if (((t == DECL_VARIABLE) && !(f_flags & F_VARIABLE)) ||
	((t == DECL_CONSTANT) && !(f_flags & F_CONSTANT)) ||
	((t == DECL_DIGITAL) && !(f_flags & F_DIGITAL)) ||
	((t == DECL_ANALOG) && !(f_flags & F_ANALOG))   ||
	((t == DECL_TIMER) && !(f_flags & F_TIMER)) ||
	((t == DECL_FIELD) && !(f_flags & F_FIELD)) ||
	((t == DECL_BUFFER) && !(f_flags & F_BUFFER)) )
	return 0;
    f_io = f_flags & (F_IN|F_OUT);
    if (f_io) {
	uint16_t dir = decl(st,i,dir) & f_io;
	if ((t==DECL_DIGITAL) && !dir)
	    return 0;
	if ((t==DECL_ANALOG) && !dir)
	    return 0;
	if ((t==DECL_BUFFER) && !dir)
	    return 0;
    }
    return 1;
}

#if !defined(CSP_REXEC_SLIM)
#if defined(CSP_HAVE_LISTING)
static int cmd_state(csp_rt_t* st, int argc, char* argv[])
{
    int i, a;
    int in_module = 0;
    index_t named[MAX_ARGV];   // explicit "show just these" decl filters (OR)
    int nnamed = 0;
    uint16_t f_flags = 0;
    
    if (!st->started) {   // -b before /resume: no leaves allocated yet
	csp_print_line("not started -- /resume to allocate and run");
	return CSP_CMD_OK;
    }

    // Tokens are OR'd: category words union, `in`/`out` narrow the direction,
    // bare names pick specific decls. `/state digital analog input` == input.
    for (a = 0; a < argc; a++) {
	const char* w = argv[a];
	int i = 0;
	
	// Both fields through ro_*: filt_table is RODATA, so on AVR a plain
	// `filt_table[i].key` reads the data space at a flash address. The
	// filter then matched nothing and `/list timers` silently listed
	// everything -- an answer, just not to the question asked.
	while(i < (int)(sizeof(filt_table)/sizeof(filt_table[0]))) {
	    if (ro_strcmp(w, (rostring_t)ro_ptr(&filt_table[i].key)) == 0) {
		f_flags |= (filter_flag_t)ro_word(&filt_table[i].flags);
		break;
	    }
	    i++;
	}
	if (f_flags == 0) {
	    const tstr_t sn = { (char*)w, strlen(w) };
	    index_t ix = csp_lookup_decl(st, &sn);
	    if ((ix != BAD_INDEX) && (nnamed < MAX_ARGV))
		named[nnamed++] = ix;
	    else {
		csp_print_lit("unknown: ");
		csp_print_str(w);
		csp_println();
	    }
	}
    }
    DBG("f_flags = 0x%04x\n", f_flags);
    if ((f_flags & F_IN) && !(f_flags & (F_DIGITAL|F_ANALOG|F_BUFFER)))
	f_flags |= (F_DIGITAL|F_ANALOG|F_BUFFER);
    if ((f_flags & F_OUT) && !(f_flags & (F_DIGITAL|F_ANALOG|F_BUFFER)))
	f_flags |= (F_DIGITAL|F_ANALOG|F_BUFFER);    
    if (!nnamed && !(f_flags & F_ANY_CAT)) // bare /state -> show everything
	f_flags = F_ALL;

    // Status line -- the germ of a future terminal status bar. mode is one of
    // three mutually exclusive run states (paused and live can't both be on).
    csp_print_lit("cycle ");
    csp_print_uint(st->cycle);
    // Measured refresh rate. Blank until the first full second has passed --
    // printing a 0 there would read as "stalled" rather than "not yet known".
    if (st->hz) {
	csp_print_lit("   ");
	csp_print_uint(st->hz);
	csp_print_lit(" Hz");
    }
    csp_print_lit("   latch ");
    if (st->latch)
	csp_print_lit("on");
    else
	csp_print_lit("off");
    csp_print_lit("   ");
    if (st->paused)
	csp_print_lit("paused");
    else if (st->live)
	csp_print_lit("live");
    else
	csp_print_lit("running");
    // THE ONLY PLACE that can say why the keystrokes are going nowhere. While
    // the console is diverted the local prompt sees nothing, so a reader with
    // no idea what ^] did has to be told here.
    if (csp_con_diverted())
	csp_print_lit("   console remote");
    // And what the tap could not keep. A hole in a relayed listing reads as
    // valid output, so the size of it is printed rather than left to be
    // discovered.
    if (csp_con_lost()) {
	csp_print_lit("   console lost ");
	csp_print_uint(csp_con_lost());
    }
    csp_println();
    csp_uart_show();
    csp_println();

    // Two passes so object INSTANCES actually appear: the globals, then each
    // object with its own fields. The old walk indexed MAKE_INDEX(0,i) -- obj 0
    // only -- so it printed the module TEMPLATE once and never p0..p9, while the
    // timers came from st->timer[] (per-object, but named bare "T", so ten
    // indistinguishable rows).
    for (i = 0; i < st->ps.nd; i++) {
	decl_t t = decl(st,i,type);
	if (t == DECL_MODULE) { in_module = 1; continue; }
	if (t == DECL_END)    { in_module = 0; continue; }
	if (in_module)        continue;   // template fields belong to the objects
	if (!state_want(st, i, f_flags, named, nnamed))
	    continue;
	state_rows(st, 0, i);
    }

    for (i = 0; i < st->ps.nd; i++) {
	index_t mx;
	int dn, base, j, m, shown = 0;
	if (decl(st,i,type) != DECL_OBJECT)
	    continue;
	mx   = decl(st, i, mq_mx);
	m    = decl(st, i, mq_m);
	dn   = decl(st, INDEX(mx), md_n);
	base = INDEX(mx) + 1;
	// Bind the instance for the whole row block: an encoded index carries a
	// selector, not an object number, so a member only resolves to THIS
	// object's storage while the context points at it. Listing runs outside
	// any rule, so there is no OP_NEW/OP_SETO to have done it.
	csp_ctx_set(st, m);
	for (j = 0; j < dn; j++) {
	    int dj = base + j;
	    decl_t t = decl(st, dj, type);
	    if (state_want(st, dj, f_flags, named, nnamed)) {
		if (!shown) {           // header only once, and only if non-empty
		    csp_println();
		    csp_print_char('#');
		    csp_print_str_at(st, decl_name_pos(st, MAKE_INDEX(0, i)));
		    csp_print_blank();
		    csp_print_str_at(st, decl_name_pos(st, mx));
		    csp_println();
		    shown = 1;
		}
		state_rows(st, CURRENT, dj);
	    }
	    if (t == DECL_TIMER)   // a timer owns the next slot too (its t0)
		j++;
	}
	csp_ctx_reset(st);
    }
    return CSP_CMD_OK;
}
#endif /* CSP_HAVE_LISTING */

// /settings -- what the unit is configured to, as opposed to what the source
// says. One row per stored entry.
//
// An ORPHAN (the path no longer names anything) is shown, not hidden and not
// dropped: the next firmware may reintroduce the name and a calibration is
// expensive to recreate, but a store that silently accumulates entries nobody
// can account for is how you end up mistrusting the whole mechanism.
static int cmd_settings(csp_rt_t* st, int argc, char* argv[])
{
    csp_setting_t s;
    int n;

    (void)argc; (void)argv;
    for (n = 0; csp_settings_get(st, n, &s); n++) {
	int status = csp_settings_status(st, &s);
	int k;

	for (k = 0; k < (int)s.plen; k++)
	    csp_print_char(s.path[k]);
	if (s.part != PART_VAL) {
	    csp_print_char('.');
	    csp_print_rostr(csp_part_name((csp_part_t)s.part));
	}
	csp_print_lit(" = ");
	if (s.vt == V_STRING) {
	    csp_print_char('"');
	    for (k = 0; k < (int)s.slen; k++)
		csp_print_char(s.str[k]);
	    csp_print_char('"');
	}
	else
	    csp_print_value(st, s.vt, s.val);
	if (status == CSP_SET_ORPHAN)
	    csp_print_lit("   // orphan");
	else if (status == CSP_SET_REFUSED)
	    csp_print_lit("   // not applied: width or type moved");
	csp_println();
    }
    if (n == 0)
	csp_print_line("no settings");
    else {
	csp_print_uint((uvalue_t)st->set_used);
	csp_print_lit(" of ");
	csp_print_uint((uvalue_t)CSP_SETTINGS_BYTES);
	// Not a ternary: csp_print_line builds a RODATA array from the literal,
	// so the text has to be one at the call site.
	if (st->set_dirty)
	    csp_print_line(" bytes, UNSAVED");
	else
	    csp_print_line(" bytes");
    }
    return CSP_CMD_OK;
}

static int cmd_reset(csp_rt_t* st, int argc, char* argv[])
{
    (void)argv;
    (void)argc;
    csp_rebuild(st);
    csp_setup(st);
    // Leave FAILSAFE. The sticky guard in OP_STI stops a RULE from bouncing the
    // device out of its safe configuration, which is exactly what it is for --
    // but the operator at the console is not a rule, and /reset is the escape
    // hatch that guard's own comment promises. Without this the only ways back
    // were /clear, which throws the program away, and a power cycle.
    // Both slots directly, not csp_set_value: a normal store lands in the
    // shadow copy and the guard above sits on the path that would commit it, so
    // the write would be politely ignored -- which is what the guard is FOR.
    // Same shape as csp_output_timer clearing running/fired in both halves.
    {
	value_t* iptr;
	value_t* optr;
	// gsx, not cs.sx: /reset means the GLOBAL State. cs.sx is a parse-time
	// cursor that points at a module's own State between #module and #end,
	// so a /reset typed mid-definition used to poke that module's State
	// instead -- the same trap csp_rt_t.gsx exists for.
	if (csp_dio_slots(st, st->gsx, &iptr, &optr) == 0)
	    iptr->i = optr->i = STATE_INIT;
    }
    csp_print_line("Reset");
    return CSP_CMD_OK;
}

#endif /* !CSP_REXEC_SLIM */
// /dump rom [slot] [offs [len]] | eeprom [offs [len]] | patch [offs [len]]
// | state -- the bytes, for a host to read.
//
// The node does not interpret what it sends: an image is the image, the store
// is the store, and the host (utils/, in Erlang) knows what they mean and
// merges a patch onto its ROM. All of them look the same on the wire:
//
//     dump rom 428 64 32             what, its whole size, offs, bytes sent
//     64 4A414D0AAC010000... 3F1C    offs, up to 32 bytes hex, CRC-16
//     .
//
// THE ONE ASKING SETS THE PACE. offs and len pick a window, so a host reads
// an image in pieces as its link allows, and a line that came back wrong --
// its CRC, over the offset (4 bytes, little endian) and the data, does not
// match -- is asked for again by its offset alone. The header is the first
// 50 bytes: one line says whether the image on the node is the one the host
// already has. A slot name is letters, so a number in its place is offs.
//
// STATE is (key, value) pairs, varints, so a small value costs a byte and the
// pairs say what they are without the host replaying the /state walk: key is
// decl << 1 for a global, (decl << 1) | 1 followed by the object for a member.
// The value is zigzagged: its signed reading, so -1 is one byte too. A TIMER
// is three varints instead of one value, read here so the host needs neither
// the bit layout nor t0: flags (1 val, 2 fired, 4 running), the period, and
// what elapsed(T) says now. A buffer is not in it yet.
static struct {
    uint32_t pos;               // offset of the next byte offered
    uint32_t from, to;          // the window sent
    uint16_t crc;               // of the current line
    uint8_t  n;                 // bytes on the current line
} dl;

// The bytes [from, to) of a `total' long dump. The head says what is sent.
static void dump_window(uint32_t total, uint32_t from, uint32_t len)
{
    dl.pos = 0;
    dl.n = 0;
    dl.from = (from < total) ? from : total;
    dl.to = (len < total - dl.from) ? dl.from + len : total;
}

// `what' in flash: on AVR a literal passed as a pointer would sit in RAM.
static void dump_begin(rostring_t what, uint32_t total, uint32_t from,
		       uint32_t len)
{
    dump_window(total, from, len);
    csp_print_lit("dump ");
    csp_print_rostr(what);
    csp_print_char(' ');
    csp_print_uint(total);
    csp_print_char(' ');
    csp_print_uint(dl.from);
    csp_print_char(' ');
    csp_print_uint(dl.to - dl.from);
    csp_println();
}

static void dump_eol(void)
{
    csp_print_char(' ');
    csp_print_hex2((uint8_t)(dl.crc >> 8));
    csp_print_hex2((uint8_t)dl.crc);
    csp_println();
    dl.n = 0;
}

static void dump_byte(uint8_t b)
{
    uint32_t at = dl.pos++;

    if ((at < dl.from) || (at >= dl.to))
	return;
    if (dl.n == 0) {
	uint8_t le[4];
	le[0] = (uint8_t)at;
	le[1] = (uint8_t)(at >> 8);
	le[2] = (uint8_t)(at >> 16);
	le[3] = (uint8_t)(at >> 24);
	dl.crc = csp_crc16(0xFFFF, le, 4, 0);
	csp_print_uint(at);
	csp_print_char(' ');
    }
    csp_print_hex2(b);
    dl.crc = csp_crc16(dl.crc, &b, 1, 0);
    if (++dl.n == 32)
	dump_eol();
}

static void dump_end(void)
{
    if (dl.n)
	dump_eol();
    csp_print_line(".");
}

// offs and len, the window's: argv[0..] past what was named. A bad number
// is a typo, not a request for everything.
static int dump_args(int argc, char* argv[], uint32_t* from, uint32_t* len)
{
    int i;

    *from = 0;
    *len = 0xFFFFFFFFUL;
    for (i = 0; (i < argc) && (i < 2); i++) {
	const char* p = argv[i];
	uint32_t v = 0;
	if (*p == '\0')
	    return -1;
	while ((*p >= '0') && (*p <= '9'))
	    v = v * 10 + (uint32_t)(*p++ - '0');
	if (*p != '\0')
	    return -1;
	if (i == 0) *from = v; else *len = v;
    }
    return (argc > 2) ? -1 : 0;
}

static int is_number(const char* p)
{
    return (*p >= '0') && (*p <= '9');
}

static void dump_varint(uint32_t v)
{
    while (v >= 0x80) {
	dump_byte((uint8_t)(v | 0x80));
	v >>= 7;
    }
    dump_byte((uint8_t)v);
}

static void dump_key(index_t di, int m)
{
    dump_varint(((uint32_t)di << 1) | (m ? 1 : 0));
    if (m)
	dump_varint((uint32_t)m);
}

static void dump_pair(index_t di, int m, uint32_t v)
{
    dump_key(di, m);
    dump_varint((v << 1) ^ (uint32_t)(-(int32_t)(v >> 31)));   // zigzag
}

// fn_elapsed's reading: since the start while running, else the period.
static void dump_timer(csp_rt_t* st, index_t ix, index_t di, int m)
{
    value_t* v = csp_dio_slot(st, ix, DIN);
    uint32_t period = value_get_t_period(v);
    uint32_t el = period;

    if (value_get_t_running(v))
	el = csp_time_ms() - csp_dio_slot(st, ix + 1, DIN)->u;  // t0, next slot
    dump_key(di, m);
    dump_varint((uint32_t)(value_get_t_val(v) |
			   (value_get_t_fired(v) << 1) |
			   (value_get_t_running(v) << 2)));
    dump_varint(period);
    dump_varint(el);
}

// Sinks for csp_eeprom_emit: one counts, for the head line; one prints.
static uint32_t dump_size;

static int dump_count(const void* buf, size_t len)
{
    (void)buf;
    dump_size += (uint32_t)len;
    return 0;
}

static int dump_put(const void* buf, size_t len)
{
    const uint8_t* p = (const uint8_t*)buf;
    while (len--)
	dump_byte(*p++);
    return 0;
}

// An array element after the first is a continuation with no name of its
// own, so /state's test (which wants a name) would leave it out: it goes with
// its head. Left out, a node's ring of pixels came to the host as P[0] alone.
static int dump_wanted(csp_rt_t* st, int i)
{
    int h = i;
    decl_t t;

    while ((h > 0) && decl(st, h, cont))
	h--;
    t = decl(st, h, type);
    return (t != DECL_BUFFER) && state_want(st, h, F_ALL, NULL, 0);
}

// One declaration's pair, or a timer's three.
static void dump_decl(csp_rt_t* st, index_t ix, index_t di, int m)
{
    if (decl(st, di, type) == DECL_TIMER)
	dump_timer(st, ix, di, m);
    else
	dump_pair(di, m, csp_value(st, ix).u);
}

static void dump_state(csp_rt_t* st)
{
    int i, n = 0, in_module = 0;

    // Counted first, so the header says how many pairs follow.
    for (i = 0; i < st->ps.nd; i++) {
	decl_t t = decl(st, i, type);
	if (t == DECL_MODULE) { in_module = 1; continue; }
	if (t == DECL_END)    { in_module = 0; continue; }
	if (!in_module && dump_wanted(st, i))
	    n++;
    }
    for (i = 0; i < st->ps.nd; i++) {
	int dn, base, j;
	index_t mx;
	if (decl(st, i, type) != DECL_OBJECT)
	    continue;
	mx = decl(st, i, mq_mx);
	dn = decl(st, INDEX(mx), md_n);
	base = INDEX(mx) + 1;
	for (j = 0; j < dn; j++) {
	    if (dump_wanted(st, base + j))
		n++;
	    if (decl(st, base + j, type) == DECL_TIMER)
		j++;
	}
    }
    csp_print_lit("dump state ");
    csp_print_uint(n);
    csp_print_char(' ');
    csp_print_uint(st->cycle);
    csp_print_char(' ');
    csp_print_uint(csp_time_ms());
    csp_println();
    dump_window(0xFFFFFFFFUL, 0, 0xFFFFFFFFUL);
    in_module = 0;
    for (i = 0; i < st->ps.nd; i++) {
	decl_t t = decl(st, i, type);
	if (t == DECL_MODULE) { in_module = 1; continue; }
	if (t == DECL_END)    { in_module = 0; continue; }
	if (!in_module && dump_wanted(st, i))
	    dump_decl(st, MAKE_INDEX(0, i), (index_t)i, 0);
    }
    for (i = 0; i < st->ps.nd; i++) {
	int dn, base, j, m;
	index_t mx;
	if (decl(st, i, type) != DECL_OBJECT)
	    continue;
	mx = decl(st, i, mq_mx);
	m  = decl(st, i, mq_m);
	dn = decl(st, INDEX(mx), md_n);
	base = INDEX(mx) + 1;
	csp_ctx_set(st, m);          // a member resolves in its object, see /state
	for (j = 0; j < dn; j++) {
	    int dj = base + j;
	    if (dump_wanted(st, dj))
		dump_decl(st, MAKE_INDEX(CURRENT, dj), (index_t)dj, i);
	    if (decl(st, dj, type) == DECL_TIMER)
		j++;
	}
	csp_ctx_reset(st);
    }
    dump_end();
}

// --- /dump info -------------------------------------------------------------
//
// What a host has to know of a node before it can drive it, or build and send
// it an image: its firmware, the format its images are in (floats, byte
// order), its limits and what it uses of them, and its flash -- the sectors,
// the regions over them and what each slot holds. Compact, in the dump's own
// frame (hex+crc lines, windows): RECORDS, each a tag byte, a length byte and
// that many bytes of varints and strings (a varint length and the bytes). A
// reader skips a tag it does not know by its length, so records can be added.
// utils/csp_node.erl info/1 reads it.
//
//   1 fw    version
//   2 fmt   ROM format version, image flags (CSP_IMG_F_*: byte order),
//           features (compiler, flash, eeprom, IEEE floats -- an image's
//           floats are IEEE on every node, the node's own need not be)
//   3 dev   the part's name                                      (flash builds)
//   4 ram   capacity, free
//   5 lim   instr, decl, string, names caps, built-in functions
//   6 use   instr, decl, string used in RAM (what the caps bound, as /mem
//           shows it), names in all; ROM decl, ROM instr, ROM string
//   7 sec   flash base, then (count, size) runs of sectors        (flash builds)
//   8 reg   kind, first, last, state [role, generation, size], name -- one per
//           region                                              (flash builds)
//   9 img   index, role, generation, size, booted -- one per linked image
//  10 eep   capacity (0 none, 0xFFFFFFFF unbounded), bytes stored
//  11 tr    (transport, units) for every transport an image can name: a bit
//           per unit really there, 0 the null device (csp_have_can in csp.h)
//  12 brd   the board, boards/<name> (CSP_BOARD_NAME)            (board builds)
//
// Two passes: one counts, so the head can say the total, one sends.

#define INFO_FW  1
#define INFO_FMT 2
#define INFO_DEV 3
#define INFO_RAM 4
#define INFO_LIM 5
#define INFO_USE 6
#define INFO_SEC 7
#define INFO_REG 8
#define INFO_IMG 9
#define INFO_EEP 10
#define INFO_TR  11
#define INFO_BRD 12

#define INFO_F_COMPILER 0x01
#define INFO_F_FLASH    0x02
#define INFO_F_EEPROM   0x04
#define INFO_F_IEEE     0x08    // the node's floats are IEEE; clear: Q16.16

// The runtime's version: the host Makefile says it with -D, Makefile.board in
// a header of its own (a -D would make arduino-cli rebuild everything on
// every commit); a build that does neither says so.
#if !defined(CSP_VERSION) && defined(__has_include)
#if __has_include("csp_version.h")
#include "csp_version.h"
#endif
#endif
#ifndef CSP_VERSION
#define CSP_VERSION "unknown"
#endif
static const char info_fw[] RODATA = CSP_VERSION;

// A board build's name (boards/<name>, csp_board.h); the host has none.
#ifdef CSP_BOARD_NAME
static const char info_brd[] RODATA = CSP_BOARD_NAME;
#endif

typedef struct {
    uint8_t n;
    uint8_t b[48];
} info_rec_t;

static uint8_t info_counting;

static void info_out(uint8_t b)
{
    if (info_counting)
	dump_size++;
    else
	dump_byte(b);
}

static void rec_varint(info_rec_t* r, uint32_t v)
{
    while ((v >= 0x80) && (r->n < sizeof(r->b))) {
	r->b[r->n++] = (uint8_t)(v | 0x80);
	v >>= 7;
    }
    if (r->n < sizeof(r->b))
	r->b[r->n++] = (uint8_t)v;
}

// A string in RAM, or (ro) in flash; cut where the record is full.
static void rec_str(info_rec_t* r, const char* s, int ro)
{
    uint8_t len = 0;
    while ((ro ? ro_byte((const uint8_t*)s + len) : (uint8_t)s[len]) &&
	   (len < 24))
	len++;
    rec_varint(r, len);
    while (len-- && (r->n < sizeof(r->b)))
	r->b[r->n++] = ro ? ro_byte((const uint8_t*)s++) : (uint8_t)*s++;
}

static void rec_send(uint8_t tag, info_rec_t* r)
{
    uint8_t i;
    info_out(tag);
    info_out(r->n);
    for (i = 0; i < r->n; i++)
	info_out(r->b[i]);
    r->n = 0;
}

// What the node has of a transport_t. Here and not in csp_transport.c: that
// file holds the weak defaults, and a caller beside them could have them
// folded in at compile time.
static uint32_t info_have(uint8_t tr)
{
    switch (tr) {
    case TR_CAN:     return csp_have_can();
    case TR_I2C:     return csp_have_i2c();
    case TR_SPI:     return csp_have_spi();
    case TR_UDP:     return csp_have_udp();
    case TR_TCP:     return csp_have_tcp();
    case TR_UART:    return csp_have_uart();
    case TR_SMS:     return csp_have_sms();
    case TR_ONEWIRE: return csp_have_onewire();
    case TR_CONSOLE:
    case TR_REPL:    return (CSP_CONSOLE_BYTES > 0) ? 1 : 0;
    default:         return 0;
    }
}

static void info_emit(csp_rt_t* st)
{
    info_rec_t r;
    int i, n;
    uint32_t cap;

    r.n = 0;
    rec_str(&r, info_fw, 1);
    rec_send(INFO_FW, &r);

#ifdef CSP_BOARD_NAME
    rec_str(&r, info_brd, 1);
    rec_send(INFO_BRD, &r);
#endif

    rec_varint(&r, ROM_FORMAT_VERSION);
    rec_varint(&r, CSP_IMG_FLAGS);
    cap = csp_eeprom_capacity();
    rec_varint(&r,
#if defined(CSP_HAVE_COMPILER)
	       INFO_F_COMPILER
#else
	       0
#endif
#if defined(CSP_HAVE_FLASH)
	       | INFO_F_FLASH
#endif
	       | ((cap != CSP_EEPROM_NONE) ? INFO_F_EEPROM : 0)
	       | (FVALUE_IS_FIXPOINT ? 0 : INFO_F_IEEE));
    rec_send(INFO_FMT, &r);

    rec_varint(&r, csp_system_ram_capacity());
    rec_varint(&r, ram_free(st));
    rec_send(INFO_RAM, &r);

    rec_varint(&r, MAX_INSTRS);
    rec_varint(&r, MAX_DECLS);
    rec_varint(&r, MAX_STR_BUF);
    rec_varint(&r, MAX_NAMEIDS);
    rec_varint(&r, ro_byte(&csp_num_builtin_funcs));
    rec_send(INFO_LIM, &r);

    rec_varint(&r, st->ps.nn - st->rom_nn);
    rec_varint(&r, st->ps.nd - st->rom_nd);
    rec_varint(&r, st->ps.strp - st->rom_strp);
    rec_varint(&r, st->ps.nstr);
    rec_varint(&r, st->rom_nd);
    rec_varint(&r, st->rom_nn);
    rec_varint(&r, st->rom_strp);
    rec_send(INFO_USE, &r);

#if defined(CSP_HAVE_FLASH)
    {
	const csp_device_t* d = csp_device();
	uint8_t k;
	if (d != NULL) {
	    rec_str(&r, d->name, 0);
	    rec_send(INFO_DEV, &r);
	    // the sectors as runs of one size: a part has few distinct sizes
	    rec_varint(&r, d->flash.base);
	    for (k = 0; k < d->flash.n; ) {
		uint8_t j = k;
		while ((j < d->flash.n) && (d->flash.size[j] == d->flash.size[k]))
		    j++;
		rec_varint(&r, (uint32_t)(j - k));
		rec_varint(&r, d->flash.size[k]);
		k = j;
	    }
	    rec_send(INFO_SEC, &r);
	    for (k = 0; k < d->nregion; k++) {
		const csp_region_t* rg = &d->region[k];
		csp_image_header_t fh;
		int sl = (rg->kind == CSP_REG_APP) ? region_image(d, rg, &fh)
						   : SLOT_NONE;
		rec_varint(&r, rg->kind);
		rec_varint(&r, rg->first);
		rec_varint(&r, rg->last);
		rec_varint(&r, (uint32_t)sl);
		if (sl == SLOT_IMAGE) {
		    rec_varint(&r, fh.role);
		    rec_varint(&r, fh.generation);
		    rec_varint(&r, fh.size);
		}
		rec_str(&r, rg->name, 0);
		rec_send(INFO_REG, &r);
	    }
	}
    }
#endif

    n = csp_image_count();
    for (i = 0; i < n; i++) {
	csp_image_header_t h;
	if (!csp_image_is(csp_image_at(i)))
	    continue;                    // an empty slot
	h = ro_header((const csp_image_header_t*)csp_image_at(i));
	rec_varint(&r, (uint32_t)i);
	rec_varint(&r, h.role);
	rec_varint(&r, h.generation);
	rec_varint(&r, h.size);
	rec_varint(&r, (i == st->image_no) ? 1 : 0);
	rec_send(INFO_IMG, &r);
    }

    {
	int stored = csp_eeprom_stored();
	rec_varint(&r, (cap == CSP_EEPROM_NONE) ? 0 :
		   (cap == CSP_EEPROM_UNBOUNDED) ? 0xFFFFFFFFUL : cap);
	rec_varint(&r, (stored < 0) ? 0 : (uint32_t)stored);
	rec_send(INFO_EEP, &r);
    }

    {
	uint8_t tr;
	for (tr = TR_CAN; tr <= TR_ONEWIRE; tr++) {
	    rec_varint(&r, tr);
	    rec_varint(&r, info_have(tr));
	}
	rec_send(INFO_TR, &r);
    }
}

// /dump get's answer: per name a kind (csp_reply.h), then 4 bytes little
// endian, or a string's length and characters; CSP_NV_NONE alone for a name
// not there, CSP_NV_NOT_ONE for one that is not one value.
static void get_emit(csp_rt_t* st, int argc, char* argv[],
		     int (*sink)(const void*, size_t))
{
    uint8_t b[5];
    uint32_t u;
    int i, k;

    for (i = 0; i < argc; i++) {
	int r = csp_name_get(st, argv[i], (uint8_t)strlen(argv[i]), &b[0], &u);
	if (r < 0) {
	    b[0] = (r == -1) ? CSP_NV_NONE : CSP_NV_NOT_ONE;
	    sink(b, 1);
	    continue;
	}
	if (b[0] == CSP_NV_STRING) {
	    b[1] = csp_str_len(st, (sindex_t)u);
	    sink(b, 2);
	    for (k = 0; k < b[1]; k++) {
		uint8_t c = csp_str_char(st, (sindex_t)u, k);
		sink(&c, 1);
	    }
	    continue;
	}
	b[1] = (uint8_t)u;
	b[2] = (uint8_t)(u >> 8);
	b[3] = (uint8_t)(u >> 16);
	b[4] = (uint8_t)(u >> 24);
	sink(b, 5);
    }
}

// A refusal from /dump or /patch: `ERR code', the words on the host (see
// csp_reply.h). re_say_n adds a number: where in a stream, which error.
static void re_say_n(uint8_t code, uint32_t n, int with_n)
{
    csp_print_lit("ERR ");
    csp_print_uint(code);
    if (with_n) {
	csp_print_char(' ');
	csp_print_uint(n);
    }
    csp_println();
}
#define re_say(code) re_say_n((code), 0, 0)

static int cmd_dump(csp_rt_t* st, int argc, char* argv[])
{
    uint32_t k, from, len;

    if ((argc >= 1) && (ro_strcmp(argv[0], ros_dump_rom) == 0)) {
	if ((argc >= 2) && !is_number(argv[1])) {
#if defined(CSP_HAVE_FLASH)
	    // A slot, read as flash: it need not be the image running, or an
	    // image at all -- a half-arrived one is worth seeing too.
	    const csp_device_t* d = csp_device();
	    const csp_region_t* r = d ? csp_region_find(d, argv[1],
							 (int)strlen(argv[1]))
				      : NULL;
	    csp_image_header_t h;
	    uint32_t off;
	    if (dump_args(argc - 2, argv + 2, &from, &len) < 0)
		goto usage;
	    if (r == NULL) {
		re_say(RE_NO_REGION);
		return CSP_CMD_OK;
	    }
	    off = csp_region_offset(d, r);
	    if ((csp_flash_read(off, &h, sizeof(h)) != CSP_FLASH_OK) ||
		(h.magic[0] != CSP_IMAGE_MAGIC0) ||
		(h.size > csp_region_size(d, r))) {
		re_say(RE_NO_IMAGE);
		return CSP_CMD_OK;
	    }
	    dump_begin(ros_dump_rom, h.size, from, len);
	    for (k = 0; k < dl.to; k++) {
		uint8_t b = 0;
		if ((k >= dl.from) &&
		    (csp_flash_read(off + k, &b, 1) != CSP_FLASH_OK))
		    break;
		dump_byte(b);
	    }
	    dump_end();
#else
	    re_say(RE_NO_FLASH);
#endif
	    return CSP_CMD_OK;
	}
	{
	    // The image running: the slot it was booted from, or -- image_no -1,
	    // which is every board without the registry (AVR, play) -- the
	    // firmware's own rom_image, which is what csp_load_rom fell back to.
	    const uint8_t* base = (st->image_no >= 0) ?
		csp_image_at(st->image_no) : ro_ref(&rom_image).base;
	    csp_image_header_t h;
	    if (dump_args(argc - 1, argv + 1, &from, &len) < 0)
		goto usage;
	    if (base == NULL) {
		re_say(RE_NO_IMAGE);
		return CSP_CMD_OK;
	    }
	    h = ro_header((const csp_image_header_t*)base);
	    dump_begin(ros_dump_rom, h.size, from, len);
	    for (k = 0; k < dl.to; k++)
		dump_byte((k >= dl.from) ? ro_byte(base + k) : 0);
	    dump_end();
	}
	return CSP_CMD_OK;
    }
    if ((argc >= 1) && (ro_strcmp(argv[0], ros_dump_eeprom) == 0)) {
	int n = csp_eeprom_stored();
	uint8_t b;
	if (dump_args(argc - 1, argv + 1, &from, &len) < 0)
	    goto usage;
	if (n < 0) {
	    re_say(RE_NOTHING_STORED);
	    return CSP_CMD_OK;
	}
	dump_begin(ros_dump_eeprom, (uint32_t)n, from, len);
	if (csp_eeprom_open_read() == 0) {
	    for (k = 0; k < dl.to; k++) {
		if (csp_eeprom_read(&b, 1) < 0)
		    break;
		dump_byte(b);
	    }
	    csp_eeprom_close();
	}
	dump_end();
	return CSP_CMD_OK;
    }
    if ((argc >= 1) && (ro_strcmp(argv[0], ros_cmd_patch) == 0)) {
	// What runs on top of the ROM now, saved or not: what /save would write.
	if (dump_args(argc - 1, argv + 1, &from, &len) < 0)
	    goto usage;
	dump_size = 0;
	csp_eeprom_emit(st, dump_count);
	dump_begin(ros_cmd_patch, dump_size, from, len);
	csp_eeprom_emit(st, dump_put);
	dump_end();
	return CSP_CMD_OK;
    }
    if ((argc >= 1) && (ro_strcmp(argv[0], ros_dump_info) == 0)) {
	if (dump_args(argc - 1, argv + 1, &from, &len) < 0)
	    goto usage;
	dump_size = 0;
	info_counting = 1;
	info_emit(st);
	info_counting = 0;
	dump_begin(ros_dump_info, dump_size, from, len);
	info_emit(st);
	dump_end();
	return CSP_CMD_OK;
    }
    if ((argc >= 2) && (ro_strcmp(argv[0], ros_dump_get) == 0)) {
	// Values by name, now: a kind and the bits each (get_emit).
	if (!st->started) {
	    re_say(RE_NOT_STARTED);
	    return CSP_CMD_OK;
	}
	dump_size = 0;
	get_emit(st, argc - 1, argv + 1, dump_count);
	dump_begin(ros_dump_get, dump_size, 0, 0xFFFFFFFFUL);
	get_emit(st, argc - 1, argv + 1, dump_put);
	dump_end();
	return CSP_CMD_OK;
    }
    if ((argc == 1) && (ro_strcmp(argv[0], ros_cmd_state) == 0)) {
	if (!st->started) {
	    re_say(RE_NOT_STARTED);
	    return CSP_CMD_OK;
	}
	dump_state(st);
	return CSP_CMD_OK;
    }
usage:
    re_say(RE_USAGE);
    return CSP_CMD_OK;
}

// The hex lines' pieces, for /upgrade and /patch alike.
#define UP_LINE_MAX 64

static int hexval(char c)
{
    if ((c >= '0') && (c <= '9')) return c - '0';
    if ((c >= 'a') && (c <= 'f')) return c - 'a' + 10;
    if ((c >= 'A') && (c <= 'F')) return c - 'A' + 10;
    return -1;
}

// A decimal number at *pp, the pointer moved past it; -1 if there is none.
static int up_number(char** pp, uint32_t* v)
{
    char* p = *pp;

    if ((*p < '0') || (*p > '9'))
	return -1;
    *v = 0;
    while ((*p >= '0') && (*p <= '9'))
	*v = *v * 10 + (uint32_t)(*p++ - '0');
    *pp = p;
    return 0;
}

// Hex at *pp into out (at most max bytes), up to a space or the end.
static int up_hex(char** pp, uint8_t* out, int max)
{
    char* p = *pp;
    int n = 0, hi, lo;

    while ((*p != ' ') && (*p != '\0')) {
	hi = hexval(p[0]);
	lo = (hi < 0) ? -1 : hexval(p[1]);
	if ((lo < 0) || (n >= max))
	    return -1;
	out[n++] = (uint8_t)((hi << 4) | lo);
	p += 2;
    }
    *pp = p;
    return n;
}

#if defined(CSP_HAVE_FLASH)
// --- firmware upgrade mode ---------------------------------------------------
//
// One region, lines as /dump sends them, `.` to finish. Nothing fancy on
// purpose: this runs with execution stopped, over the same UART the prompt
// uses, on a board whose storage is being rewritten underneath it.
//
//     /upgrade A                         OK 16384 bytes, ...
//     0 4A414D0A... 3F1C                 OK 32
//     32 ... 81A2  (torn on the way)     ERR crc 32
//     64 ...                             (nothing: 32 is wanted)
//     32 ... 81A2                        OK 64
//     . 428 C1D2                         OK 428 crc C1D2
//
// A line is its offset, its bytes in hex and a CRC-16 over the offset (4
// bytes, little endian) and the bytes. Only the NEXT offset is taken, so the
// sender may run ahead and the receiver needs no more than its one block: a
// line gone wrong is said once, and everything is let by until that offset
// comes again -- the sender winds back to it. `. SIZE CRC' checks the whole
// before the header is stamped; a bare `.' is taken too, as from a hand.
// `/upgrade ?' says where the transfer is, for a sender that lost the line
// and came back.
//
// WHY HEX AND NOT BINARY. The line reader is what receives this, and a binary
// stream cannot be told apart from a stuck link or a half-typed command. Hex
// costs twice the bytes and buys a stream that is still text: an interrupted
// transfer leaves a prompt, not a parser in an unknown state.
//
// WHY BLOCK BY BLOCK AND NOT ONE BUFFERED IMAGE. An image can be larger than
// the arena, and the arena is the program's. Writing as it arrives means an
// interrupted transfer leaves a half-written slot -- which is exactly the case
// A/B slots exist for, and is why csp_flash_writable refuses the last failsafe.
#define UP_BLOCK 512

// THE FIRST BLOCK IS WRITTEN LAST.
//
// The image header is at byte 0, and its CRC covers only itself -- so a
// transfer that dies after the first block leaves a header that reads as
// perfectly valid describing bytes that never arrived. /images said "ROM
// gen=0 size=1316" about a slot holding 160 bytes.
//
// Holding block 0 back until the terminator makes the slot self-describing
// with no extra reads and no CRC walk: a torn transfer leaves 0xff where the
// magic goes, which is the same thing an erased slot says, which is the truth.
// It costs one more block of static RAM, and it is the reason nothing else
// here has to ask "did all of it arrive".
static struct {
    const csp_region_t* region;
    uint32_t            off;          // next flash offset to write
    uint32_t            room;         // bytes the region holds
    uint16_t            fill;         // bytes staged in buf
    uint16_t            crc;          // over everything received
    uint32_t            total;
    uint8_t             failed;
    uint8_t             nak;          // a line was refused: quiet until it comes
    uint8_t             have_first;   // block 0 is in `first`, not in flash
    uint8_t             buf[UP_BLOCK];
    uint8_t             first[UP_BLOCK];
} up;

static int up_flush(csp_rt_t* st)
{
    const csp_device_t* d = csp_device();
    int e;

    (void)st;
    if (up.fill == 0)
	return CSP_FLASH_OK;
    // Pad to a whole block with 0xFF -- erased flash -- so the tail is
    // indistinguishable from never-written and the block is a legal size.
    memset(up.buf + up.fill, 0xFF, UP_BLOCK - up.fill);
    up.fill = 0;
    if (!up.have_first) {
	memcpy(up.first, up.buf, UP_BLOCK);
	up.have_first = 1;
	up.off += UP_BLOCK;
	return CSP_FLASH_OK;
    }
    e = csp_flash_write(csp_region_offset(d, up.region) + up.off,
			up.buf, UP_BLOCK);
    up.off += UP_BLOCK;
    return e;
}

// The last write of the transfer: block 0, once everything after it is down.
//
// And the one place the transfer is CHECKED AGAINST ITSELF. Holding the header
// back catches a transfer that stopped; it does not catch one that ended
// tidily on a file that was already short -- `.` after 160 bytes of a 1316
// byte image is a complete transfer of an incomplete image, and looks like
// success from every angle except this one. The header states the size; the
// receiver counted the bytes. If they disagree, nothing gets stamped.
static int up_commit(void)
{
    const csp_device_t* d = csp_device();
    csp_image_header_t h;

    if (!up.have_first)
	return CSP_FLASH_OK;              // nothing was ever received
    memcpy(&h, up.first, sizeof(h));
    if ((h.magic[0] == CSP_IMAGE_MAGIC0) && (h.magic[1] == CSP_IMAGE_MAGIC1) &&
	(h.magic[2] == CSP_IMAGE_MAGIC2) && (h.magic[3] == CSP_IMAGE_MAGIC3) &&
	(csp_crc16(0xFFFF, &h, sizeof(h) - sizeof(uint16_t), 0) == h.crc_hdr) &&
	(h.size != up.total))
	return CSP_FLASH_ERR;
    return csp_flash_write(csp_region_offset(d, up.region), up.first, UP_BLOCK);
}

static int up_byte(csp_rt_t* st, uint8_t b)
{
    if (up.total >= up.room) {
	up.failed = 1;
	return -1;
    }
    up.crc = csp_crc16(up.crc, &b, 1, 0);
    up.buf[up.fill++] = b;
    up.total++;
    if (up.fill == UP_BLOCK)
	return (up_flush(st) == CSP_FLASH_OK) ? 0 : -1;
    return 0;
}

// Refused, and said ONCE: the sender may be lines ahead, and each of those
// answered would bury the one offset it has to go back to.
static void up_refuse(const char* why)
{
    if (up.nak)
	return;
    up.nak = 1;
    csp_print_lit("ERR ");
    csp_print_str(why);
    csp_print_char(' ');
    csp_print_uint(up.total);
    csp_println();
}

static void up_print_crc(uint16_t c)
{
    csp_print_hex2((uint8_t)(c >> 8));
    csp_print_hex2((uint8_t)c);
}

// A line while the mode is active. Returns 1 if it was consumed.
static int csp_upgrade_line(csp_rt_t* st, char* line)
{
    uint8_t data[UP_LINE_MAX], le[4];
    uint32_t offs, crc, size;
    char* p = line;
    int n, k;

    if (!st->up_active)
	return 0;

    if ((strcmp(line, "/upgrade ?") == 0) || (strcmp(line, "?") == 0)) {
	csp_print_lit("at ");
	csp_print_uint(up.total);
	csp_println();
	return 1;
    }
    if (line[0] == '.') {
	st->up_active = 0;
	if (up.failed) {
	    csp_print_line("ERR data");             // overflow or a write failed
	    return 1;
	}
	// `. SIZE CRC': the whole, as the sender counted it
	p = line + 1;
	while (*p == ' ')
	    p++;
	if (*p != '\0') {
	    if ((up_number(&p, &size) < 0) || (*p++ != ' ') ||
		(up_hex(&p, le, 2) != 2) || (size != up.total) ||
		((uint16_t)((le[0] << 8) | le[1]) != up.crc)) {
		csp_print_line("ERR image -- slot is erased");
		return 1;
	    }
	}
	if (up_flush(st) != CSP_FLASH_OK) {
	    csp_print_line("ERR write");
	    return 1;
	}
	if (up_commit() != CSP_FLASH_OK) {
	    csp_print_line("ERR incomplete -- slot is erased");
	    return 1;
	}
	csp_print_lit("OK ");
	csp_print_uint(up.total);
	csp_print_lit(" crc ");
	up_print_crc(up.crc);
	csp_println();
	return 1;
    }
    // Abandon: leaves the slot erased and says so. Better than a silent exit --
    // the slot is NOT bootable now and the operator has to know that.
    if ((line[0] == '!') && (line[1] == '\0')) {
	st->up_active = 0;
	csp_print_line("ERR aborted -- slot is erased");
	return 1;
    }
    // Once it has gone wrong for good, say so ONCE. The rest of the transfer
    // is still coming -- kilobytes of it -- and a line of error per line of
    // hex buries the one that named the cause.
    if (up.failed)
	return 1;
    if ((up_number(&p, &offs) < 0) || (*p++ != ' ') ||
	((n = up_hex(&p, data, UP_LINE_MAX)) <= 0) || (*p++ != ' ') ||
	(up_hex(&p, le, 2) != 2) || (*p != '\0')) {
	up_refuse("line");
	return 1;
    }
    if (offs != up.total) {
	up_refuse("offs");
	return 1;
    }
    crc = (uint32_t)((le[0] << 8) | le[1]);
    le[0] = (uint8_t)offs;
    le[1] = (uint8_t)(offs >> 8);
    le[2] = (uint8_t)(offs >> 16);
    le[3] = (uint8_t)(offs >> 24);
    if (csp_crc16(csp_crc16(0xFFFF, le, 4, 0), data, (size_t)n, 0) !=
	(uint16_t)crc) {
	up_refuse("crc");
	return 1;
    }
    up.nak = 0;
    for (k = 0; k < n; k++) {
	if (up_byte(st, data[k]) < 0) {
	    up.failed = 1;
	    csp_print_line("ERR full");
	    return 1;
	}
    }
    csp_print_lit("OK ");
    csp_print_uint(up.total);
    csp_println();
    return 1;
}

static int cmd_upgrade(csp_rt_t* st, int argc, char* argv[])
{
    const csp_device_t* d = csp_device();
    const csp_region_t* r;
    int guard;

    if (argc < 1) {
	csp_print_line("ERR usage: /upgrade <region> [force] | ?");
	return CSP_CMD_OK;
    }
    if (strcmp(argv[0], "?") == 0) {           // asked while not upgrading
	csp_print_line("ERR not upgrading");
	return CSP_CMD_OK;
    }
    if (d == NULL) {
	csp_print_line("ERR no flash on this build");
	return CSP_CMD_OK;
    }
    r = csp_region_find(d, argv[0], (int)strlen(argv[0]));
    if (r == NULL) {
	csp_print_line("ERR no such region");
	return CSP_CMD_OK;
    }
    // What the operator loses by starting.
    //
    // /upgrade stops execution and the board is power-cycled afterwards, so
    // anything typed at the prompt and not /saved is gone -- and it is gone
    // three minutes into a transfer, which is not when to find out. REFUSED
    // rather than warned: on a serial line a warning scrolls past behind the
    // hex, and the next thing that happens is an erase.
    //
    // `force` as a second word is the whole confirmation. It is not a flag for
    // convenience -- it is the operator saying the RAM program is expendable,
    // which is a thing only they know.
    if ((argc < 2) &&
	(((uvalue_t)(st->ps.nd - st->rom_nd) != (uvalue_t)st->ee_nd) ||
	 ((uvalue_t)(st->ps.nn - st->rom_nn) != (uvalue_t)st->ee_nn))) {
	csp_print_lit("ERR unsaved -- ");
	csp_print_uint((uvalue_t)(st->ps.nd - st->rom_nd));
	csp_print_lit(" RAM decls, ");
	csp_print_uint((uvalue_t)(st->ps.nn - st->rom_nn));
	csp_print_line(" RAM instrs; /save first, or add: force");
	return CSP_CMD_OK;
    }
    // The same guard csp_flash_put applies, asked EARLY so the refusal comes
    // before the erase rather than after a transfer.
    if ((guard = csp_flash_writable(d, r)) != CSP_FLASH_OK) {
	csp_print_line("ERR protected");
	return CSP_CMD_OK;
    }
    // ...and the one that guard cannot answer: is this the slot the running
    // image is in. That is a fact about st, not about the map.
    //
    // It did not arise while the image was linked into the runtime -- that
    // region is refused anyway. It arises the moment the image is placed in an
    // application slot, which is where it belongs: flash is memory-mapped on
    // this part and the program executes IN PLACE, so erasing its slot pulls
    // the program out from under the interpreter mid-command.
    if ((st->image_no >= 0) &&
	csp_region_holds_ptr(d, r, csp_image_at(st->image_no))) {
	csp_print_line("ERR running -- that slot holds the image now executing");
	return CSP_CMD_OK;
    }
    if (csp_flash_erase(r->first, r->last) != CSP_FLASH_OK) {
	csp_print_line("ERR erase");
	return CSP_CMD_OK;
    }

    // Execution stops for the duration. Not politeness: rules firing while the
    // flash controller is mid-write change the timing it was given, and there
    // is nothing useful for the program to do meanwhile.
    st->paused = 1;

    memset(&up, 0, sizeof(up));
    up.region = r;
    up.room   = csp_region_size(d, r);
    up.crc    = 0xFFFF;
    st->up_active = 1;

    csp_print_lit("OK ");
    csp_print_uint(up.room);
    csp_print_line(" bytes, lines: offs hex crc, then '.' ('!' aborts)");
    return CSP_CMD_OK;
}
#endif // CSP_HAVE_FLASH

// --- patch receive mode ------------------------------------------------------
//
// /patch: what a host sends to change this node -- for a node with no compiler
// of its own (CSP_EXEC_ONLY), or any other. ./cs node makes it. The lines are
// /upgrade's (offs hex crc, `. SIZE CRC' to end, `!' aborts, `?' where), and
// a refusal is a number (csp_reply.h). Two kinds of stream, by the head:
//
// "CSPD", program lines compiled on the host: its csp runs this node's image
// (--image) with its patch, takes the lines as typed, and sends what that
// added. A head of 24 bytes, little endian,
//
//     "CSPD"  version 1  CSP_IMG_FLAGS  rom_fp:2  have_nd:2 have_nn:2
//     n_decl:2  n_instr:2  nq:2  n_dis:2  ch_decl:2  ch_instr:2
//
// -- the declarations and instructions the patch RUNNING here has (have_*,
// what the host built on), how many it adds, the object count after, the rule
// count of the #disable set, how many of the patch's own records it changes --
// then, in this node's order (/dump patch's records):
//
//     n_decl declarations          to their places, below the ones there
//     ch_decl  x (index:2, decl)   a declaration of the patch, changed
//     ch_instr x (index:2, instr)  an instruction of the patch, changed
//     n_instr instructions
//     the #disable bitmap
//
// A typed line changes a little of what is there as well as adding: a name
// goes into the string segment that has room, a variable read by a new rule
// is marked. Those are the patch's own records, never the image's.
//
// "CSPN", values by name -- what /dump get reads, the other way -- and what
// to do after:
//
//     "CSPN"  version 1  ops  size:2
//
// then `size' bytes of records: the name's length and the name, as /state
// writes it (X, s1.X, X[2]), then a kind (csp_reply.h: CSP_NV_*) and four
// bytes little endian, or for a string its length and characters. A float is
// IEEE bits, an integer set on a float converted. Every name is checked
// before any is set; each is set as `> Name = value' would, committed at once
// so the next /dump reads it, a #param recorded as a setting. ops PN_SAVE:
// /save after. No records and PN_SAVE is a save.
//
// Nothing the program runs is written before the last line has come and been
// checked: what comes waits in free pool below the declarations (a new
// declaration goes to its place there), and at `.' it is laid in -- and for a
// program, the derived tables are rebuilt as after a typed line. A transfer
// that stops leaves the program as it was. Execution waits meanwhile.
#define PT_HEAD 24
#define PN_HEAD 8
#define PN_SAVE 0x01
#define PT_CHD  (2 + sizeof(csp_decl_t))     // a changed declaration
#define PT_CHI  (2 + sizeof(csp_instr_t))    // a changed instruction

static struct {
    uint8_t  head[PT_HEAD];
    uint8_t  hlen;                 // PT_HEAD, or PN_HEAD once it says CSPN
    uint8_t  rec[sizeof(csp_decl_t)];
    uint16_t n_decl, n_instr, nq, n_dis, ch_decl, ch_instr;
    uint32_t total, need;          // bytes received, bytes the stream holds
    uint16_t crc;
    uint8_t  nak, failed, was_paused;
    size_t   stage;                // pool offset the rest waits at
    set_group_t dis[BITSET_GROUPS(MAX_DIS_RULES)];
    set_group_t old_dis[BITSET_GROUPS(MAX_DIS_RULES)];
} pt;

#define PT_DIS_BYTES(n) \
    ((size_t)BITSET_GROUPS((n) > MAX_DIS_RULES ? MAX_DIS_RULES : (n)) \
     * sizeof(set_group_t))
#define PT_VALUES (pt.head[3] == 'N')

static uint16_t pt_u16(int at)
{
    return (uint16_t)(pt.head[at] | (pt.head[at + 1] << 8));
}

// RAM declarations, in bytes: they end the pool, and what waits goes below.
static size_t pt_decl_bytes(csp_rt_t* st, uint16_t more)
{
    return (size_t)(st->ps.nd - st->rom_nd + more) * sizeof(csp_decl_t);
}

// Where the transfer stands now, from the head: what it is for, and room.
static int pt_check_head(csp_rt_t* st)
{
    size_t db, wait;

    if ((pt.head[0] != 'C') || (pt.head[1] != 'S') || (pt.head[2] != 'P') ||
	((pt.head[3] != 'D') && (pt.head[3] != 'N')) || (pt.head[4] != 1))
	return RE_NOT_PATCH;
    if (PT_VALUES) {                // names: for whatever the node runs
	wait = pt_u16(6);
	if (wait && !st->started)
	    return RE_NOT_STARTED;
	pt.need = PN_HEAD + (uint32_t)wait;
	db = pt_decl_bytes(st, 0);
    }
    else {
	if (pt_u16(6) != st->rom_fp)
	    return RE_OTHER_IMAGE;
	if (pt.head[5] != CSP_IMG_FLAGS)
	    return RE_FORMAT;
	if ((pt_u16(8) != (uint16_t)(st->ps.nd - CSP_BASE_ND(st))) ||
	    (pt_u16(10) != (uint16_t)(st->ps.nn - CSP_BASE_NN(st))))
	    return RE_OTHER_PATCH;
	pt.n_decl  = pt_u16(12);
	pt.n_instr = pt_u16(14);
	pt.nq      = pt_u16(16);
	pt.n_dis   = pt_u16(18);
	pt.ch_decl = pt_u16(20);
	pt.ch_instr = pt_u16(22);
	wait = (size_t)pt.ch_decl * PT_CHD + (size_t)pt.ch_instr * PT_CHI +
	    (size_t)pt.n_instr * sizeof(csp_instr_t);
	pt.need = PT_HEAD + (uint32_t)pt.n_decl * sizeof(csp_decl_t) +
	    (uint32_t)wait + PT_DIS_BYTES(pt.n_dis);
	db = pt_decl_bytes(st, pt.n_decl);
	if (((st->ps.nd - st->rom_nd) + pt.n_decl > MAX_DECLS) ||
	    ((st->ps.nn - st->rom_nn) + pt.n_instr > MAX_INSTRS) ||
	    !mem_fits(st, (size_t)pt.n_decl * sizeof(csp_decl_t) +
		      (size_t)pt.n_instr * sizeof(csp_instr_t)))
	    return RE_FULL;
    }
    // The rest waits right below the declarations; the derived tables end at
    // mid, and must stay clear of both.
    if (st->mem_limit < db + CSP_A8(wait) + CSP_SCRATCH + st->mid)
	return RE_FULL;
    pt.stage = st->mem_limit - db - CSP_A8(wait);
    return 0;
}

// A line refused, and said ONCE (see up_refuse): where the stream stands.
static void pt_refuse(uint8_t why)
{
    if (pt.nak)
	return;
    pt.nak = 1;
    re_say_n(why, pt.total, 1);
}

// One byte of the stream, to where it goes.
static int pt_byte(csp_rt_t* st, uint8_t b)
{
    uint32_t at = pt.total;
    uint32_t d0 = PT_HEAD;
    uint32_t w0 = d0 + (uint32_t)pt.n_decl * sizeof(csp_decl_t);
    uint32_t b0 = w0 + (uint32_t)pt.ch_decl * PT_CHD +
	(uint32_t)pt.ch_instr * PT_CHI +
	(uint32_t)pt.n_instr * sizeof(csp_instr_t);
    if ((at >= pt.hlen) && (at >= pt.need))
	return RE_LONG;                             // more than the head said
    pt.crc = csp_crc16(pt.crc, &b, 1, 0);
    pt.total++;
    if (at == 3)
	pt.hlen = (b == 'N') ? PN_HEAD : PT_HEAD;
    if (at < pt.hlen) {
	pt.head[at] = b;
	return (at == (uint32_t)pt.hlen - 1) ? pt_check_head(st) : 0;
    }
    if (PT_VALUES)
	((uint8_t*)st->mem)[pt.stage + (at - PN_HEAD)] = b;
    else if (at < w0) {                             // a new declaration
	uint32_t k = (at - d0) % sizeof(csp_decl_t);
	pt.rec[k] = b;
	if (k == sizeof(csp_decl_t) - 1)
	    memcpy(ram_decl_at(st, st->ps.nd + (at - d0) / sizeof(csp_decl_t)),
		   pt.rec, sizeof(csp_decl_t));
    }
    else if (at < b0)                               // the rest, waiting
	((uint8_t*)st->mem)[pt.stage + (at - w0)] = b;
    else
	((uint8_t*)pt.dis)[at - b0] = b;
    return 0;
}

// Everything is here and checked: it joins the program.
static int pt_commit(csp_rt_t* st)
{
    index_t nd0 = st->ps.nd, nn0 = st->ps.nn, nq0 = st->ps.nq;
    csp_undo_t u;
    const uint8_t* w;
    uint16_t k;

    if (pt.stage < st->mid + CSP_SCRATCH)          // the tables grew into it
	return RE_FULL;
    // Every change names a record of the patch running here: checked before
    // any is laid in, so a bad one leaves nothing half done.
    w = st->mem + pt.stage;
    for (k = 0; k < pt.ch_decl; k++)
	if ((uint16_t)(w[k * PT_CHD] | (w[k * PT_CHD + 1] << 8)) >=
	    (uint16_t)(nd0 - CSP_BASE_ND(st)))
	    return RE_BAD_CHANGE;
    w += (size_t)pt.ch_decl * PT_CHD;
    for (k = 0; k < pt.ch_instr; k++)
	if ((uint16_t)(w[k * PT_CHI] | (w[k * PT_CHI + 1] << 8)) >=
	    (uint16_t)(nn0 - CSP_BASE_NN(st)))
	    return RE_BAD_CHANGE;
    csp_undo_mark(st, &u);
    memcpy(pt.old_dis, st->dis_rule, sizeof(pt.old_dis));
    w = st->mem + pt.stage;
    for (k = 0; k < pt.ch_decl; k++, w += PT_CHD)
	memcpy(ram_decl_at(st, CSP_BASE_ND(st) + (w[0] | (w[1] << 8))), w + 2,
	       sizeof(csp_decl_t));
    for (k = 0; k < pt.ch_instr; k++, w += PT_CHI)
	memcpy(st->ram_instr + (CSP_BASE_NN(st) - st->rom_nn) + (w[0] | (w[1] << 8)),
	       w + 2, sizeof(csp_instr_t));
    memmove(st->ram_instr + (st->ps.nn - st->rom_nn), w,
	    (size_t)pt.n_instr * sizeof(csp_instr_t));
    st->ps.nd = (index_t)(st->ps.nd + pt.n_decl);
    st->ps.nn = (index_t)(st->ps.nn + pt.n_instr);
    st->ps.nq = pt.nq;
    csp_str_resize(st);
    csp_str_recount(st);
    memset(st->dis_rule, 0, sizeof(pt.old_dis));
    if (pt.n_dis) {
	if (pt.n_dis == (uint16_t)csp_n_rules(st))
	    memcpy(st->dis_rule, pt.dis, PT_DIS_BYTES(pt.n_dis));
	else
	    re_say(RE_DIS_DROPPED);
    }
    st->mid_stale = 1;
    if (csp_rebuild(st) < 0) {
	re_say_n(RE_LAYOUT, st->ps.err, 1);
	csp_clr_error(st);
	st->ps.nd = nd0;
	st->ps.nn = nn0;
	st->ps.nq = nq0;
	csp_str_resize(st);
	csp_str_recount(st);
	memcpy(st->dis_rule, pt.old_dis, sizeof(pt.old_dis));
	csp_rebuild(st);
	csp_setup(st);
	return -1;                                  // said
    }
    csp_setup(st);
    csp_undo_push(st, &u);
    return 0;
}

// The records, checked (apply 0) or set (apply 1): how many, or -1 with the
// refusal said -- which record, counting from 0.
static int pn_walk(csp_rt_t* st, int apply)
{
    const uint8_t* p = st->mem + pt.stage;
    const uint8_t* end = p + (pt.need - PN_HEAD);
    const char* name;
    const char* str;
    uint8_t nlen, kind, slen;
    uint32_t u;
    int n = 0, r;

    while (p < end) {
	nlen = *p++;
	name = (const char*)p;
	p += nlen;
	if (p >= end)
	    goto bad;
	kind = *p++;
	u = 0;
	str = NULL;
	slen = 0;
	if (kind == CSP_NV_STRING) {
	    if (p >= end)
		goto bad;
	    slen = *p++;
	    str = (const char*)p;
	    p += slen;
	}
	else {
	    if (p + 4 > end)
		goto bad;
	    u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
	    p += 4;
	}
	if (p > end)
	    goto bad;
	r = csp_name_set(st, name, nlen, kind, u, str, slen, apply);
	if (r < 0) {
	    re_say_n((r == -1) ? RE_NO_KEY : (r == -2) ? RE_KIND : RE_FULL,
		     (uint32_t)n, 1);
	    return -1;
	}
	n++;
    }
    return n;
bad:
    re_say(RE_LINE);
    return -1;
}

static int pn_commit(csp_rt_t* st)
{
    int n;

    if (pn_walk(st, 0) < 0)
	return -1;                                  // said
    if ((n = pn_walk(st, 1)) < 0)
	return -1;
    if (n > 0)
	csp_commit_values(st);
    if ((pt.head[5] & PN_SAVE) && (csp_eeprom_save(st) < 0)) {
	csp_clr_error(st);
	return RE_SAVE;
    }
    csp_print_lit("OK ");
    csp_print_uint((uint32_t)n);
    csp_println();
    return 0;
}

static void pt_end(csp_rt_t* st)
{
    st->pt_active = 0;
    st->paused = pt.was_paused;
}

// A line while the mode is active. Returns 1 if it was consumed.
static int csp_patch_line(csp_rt_t* st, char* line)
{
    uint8_t data[UP_LINE_MAX], le[4];
    uint32_t offs, crc, size;
    char* p = line;
    int n, k, r;

    if (!st->pt_active)
	return 0;
    if ((ro_strcmp(line, ros_patch_where) == 0) ||
	((line[0] == '?') && (line[1] == '\0'))) {
	csp_print_lit("at ");
	csp_print_uint(pt.total);
	csp_println();
	return 1;
    }
    if ((line[0] == '!') && (line[1] == '\0')) {
	pt_end(st);
	re_say(RE_ABORTED);
	return 1;
    }
    if (line[0] == '.') {
	pt_end(st);
	p = line + 1;
	while (*p == ' ')
	    p++;
	if (pt.failed)
	    r = RE_FAILED;
	else if ((*p != '\0') &&
		 ((up_number(&p, &size) < 0) || (*p++ != ' ') ||
		  (up_hex(&p, le, 2) != 2) || (size != pt.total) ||
		  ((uint16_t)((le[0] << 8) | le[1]) != pt.crc)))
	    r = RE_BAD_END;
	else if ((pt.total < pt.hlen) || (pt.total != pt.need))
	    r = RE_INCOMPLETE;
	else if (PT_VALUES)
	    r = pn_commit(st);
	else if ((r = pt_commit(st)) == 0) {
	    csp_print_lit("OK ");
	    csp_print_uint(pt.n_decl);
	    csp_print_char(' ');
	    csp_print_uint(pt.n_instr);
	    csp_println();
	}
	if (r > 0)
	    re_say((uint8_t)r);
	return 1;
    }
    if (pt.failed)
	return 1;
    if ((up_number(&p, &offs) < 0) || (*p++ != ' ') ||
	((n = up_hex(&p, data, UP_LINE_MAX)) <= 0) || (*p++ != ' ') ||
	(up_hex(&p, le, 2) != 2) || (*p != '\0')) {
	pt_refuse(RE_LINE);
	return 1;
    }
    if (offs != pt.total) {
	pt_refuse(RE_OFFS);
	return 1;
    }
    crc = (uint32_t)((le[0] << 8) | le[1]);
    le[0] = (uint8_t)offs;
    le[1] = (uint8_t)(offs >> 8);
    le[2] = (uint8_t)(offs >> 16);
    le[3] = (uint8_t)(offs >> 24);
    if (csp_crc16(csp_crc16(0xFFFF, le, 4, 0), data, (size_t)n, 0) !=
	(uint16_t)crc) {
	pt_refuse(RE_CRC);
	return 1;
    }
    pt.nak = 0;
    for (k = 0; k < n; k++) {
	if ((r = pt_byte(st, data[k])) != 0) {
	    pt.failed = 1;
	    re_say((uint8_t)r);
	    return 1;
	}
    }
    csp_print_lit("OK ");
    csp_print_uint(pt.total);
    csp_println();
    return 1;
}

static int cmd_patch(csp_rt_t* st, int argc, char* argv[])
{
    (void)argv;
    if (argc > 0) {                          // `/patch ?' while not receiving
	re_say(RE_NOT_RECEIVING);
	return CSP_CMD_OK;
    }
    memset(&pt, 0, sizeof(pt));
    pt.crc = 0xFFFF;
    pt.hlen = PT_HEAD;
    pt.was_paused = st->paused;
    st->paused = 1;
    st->pt_active = 1;
    csp_print_line("OK");
    return CSP_CMD_OK;
}

#if !defined(CSP_REXEC_SLIM)
// /pause -- freeze execution. The driver runs no cycle while paused, so you can
// inspect (/state, /list, /memory) and add rules/declarations. Edits are staged
// and integrated by /resume, keeping the running values until then.
static int cmd_pause(csp_rt_t* st, int argc, char* argv[])
{
    (void)argc; (void)argv;
    st->paused = 1;
    st->live = 0;
    st->step_left = 0;
    csp_print_line("Paused (execution stopped; edit/inspect, then /resume)");
    return CSP_CMD_OK;
}

// /step [N] -- run N cycles (default 1) and pause again.
//
// The point is not convenience, it is that SEVERAL VALUES CAN BELONG TO ONE
// CYCLE. A `> X = 1' at the prompt runs a cycle by itself, which is what a
// person poking at one thing wants; a tool with three inputs for the same
// instant would get three cycles, and then a trace replayed through the program
// no longer matches the model it came from. /pause, set them all, /step is the
// sequence that behaves the way hardware does.
//
// Implies /pause: stepping from a running program is meaningless, and asking
// for it is a clear enough statement of intent.
static int cmd_step(csp_rt_t* st, int argc, char* argv[])
{
    long n = 1;

    // argv[0] is the first ARGUMENT, and a bad one is a typo rather than a
    // request -- same reading as /undo.
    if (argc >= 1) {
	const char* p = argv[0];
	n = 0;
	while ((*p >= '0') && (*p <= '9'))
	    n = n * 10 + (*p++ - '0');
	if ((*p != '\0') || (n < 1) || (n > 0xffff))
	    return CSP_CMD_ERROR;
    }
    st->paused = 1;
    st->live = 0;
    st->step_left = (uint16_t)n;
    return CSP_CMD_OK;
}

#if defined(CSP_HAVE_FIRED)
// The held clock. A port that has one (csp_linux.c) returns csp_clock_ms from
// csp_time_ms while csp_clock_held is set.
int      csp_clock_held = 0;
uint32_t csp_clock_ms = 0;

// /clock [N] -- hold the clock and move it N ms forward (default 0: just hold
// it); /clock run, or /resume, lets it go from where it was held. A replayed
// trace says how much time passes before each step. On the wall clock it is
// however long a person takes to click, and every timer has run out by then
// -- and a panel that stops ticking a paused csp holds it so (candid's pause),
// the timers going on where they were when it ticks again.
static int cmd_clock(csp_rt_t* st, int argc, char* argv[])
{
    long n = 0;

    (void)st;
    if ((argc >= 1) && (argv[0][0] == 'r') && (argv[0][1] == 'u') &&
	(argv[0][2] == 'n') && (argv[0][3] == '\0')) {
	csp_clock_held = 0;
	// read once now: the port takes the time it was let go at from its
	// next read, and a paused csp makes none until its next step
	(void) csp_time_ms();
	return CSP_CMD_OK;
    }
    if (argc >= 1) {
	const char* p = argv[0];
	if (*p == '\0')
	    return CSP_CMD_ERROR;
	while ((*p >= '0') && (*p <= '9'))
	    n = n * 10 + (*p++ - '0');
	if ((*p != '\0') || (n > 0xffffff))
	    return CSP_CMD_ERROR;
    }
    if (!csp_clock_held) {
	csp_clock_ms = csp_time_ms();
	csp_clock_held = 1;
	(void) csp_time_ms();   // the port sees the hold now, not at a step
    }
    csp_clock_ms += (uint32_t)n;
    return CSP_CMD_OK;
}
#endif

#ifdef CSP_FAULTS
// "stuck=5" or "stuck" then "5": a mode and its number, -1 for no mode.
static int fault_arg(const char* s, const char* next, ivalue_t* n, int* used)
{
    const char* eq = strchr(s, '=');
    int len = eq ? (int)(eq - s) : (int)strlen(s);
    const char* num = eq ? eq + 1 : next;
    int m = csp_fault_mode(s, len);
    char* end;

    *n = 0;
    *used = 0;
    if (m == FAULT_NONE)
	return -1;
    if (num && *num) {
	long v = strtol(num, &end, 10);
	if (*end == '\0') {
	    *n = (ivalue_t)v;
	    *used = !eq;
	} else if (eq)
	    return -1;
    }
    return m;
}

// /fault                  the faults on, one line each
// /fault X MODE [N] ...   switch on, MODE as varp writes it (stuck1, delay=3)
// /fault X off [MODE]     switch off, every one or the one
//
// From the next commit the program reads X through them; the world goes on
// writing X.true. See the faults in csp_rt.c.
static int cmd_fault(csp_rt_t* st, int argc, char* argv[])
{
    index_t ix;
    uint16_t modes;
    ivalue_t truev, n;
    int i, m, used;

    if (argc == 0) {
	for (i = 0; csp_fault_at(i, &ix, &modes, &truev); i++) {
	    csp_print_str_at(st, decl_name_pos(st, ix));
	    for (m = 1; m < FAULT_NMODES; m++) {
		if (modes & (1u << m)) {
		    char w[24];
		    csp_fault_word(ix, m, w, sizeof(w));
		    csp_print_char(' ');
		    csp_print_str(w);
		}
	    }
	    csp_print_lit("  (true ");
	    csp_print_int(truev);
	    csp_print_line(")");
	}
	if (i == 0)
	    csp_print_line("no faults");
	return CSP_CMD_OK;
    }
    {
	const tstr_t sn = { argv[0], (int)strlen(argv[0]) };
	ix = csp_lookup_decl(st, &sn);
    }
    if (ix == BAD_INDEX) {
	csp_print_lit("unknown: ");
	csp_print_str(argv[0]);
	csp_println();
	return CSP_CMD_ERROR;
    }
    if (argc < 2)
	return CSP_CMD_ERROR;
    if (strcmp(argv[1], "off") == 0) {
	m = FAULT_NONE;
	if ((argc > 2) && ((m = fault_arg(argv[2], NULL, &n, &used)) < 0))
	    return CSP_CMD_ERROR;
	csp_fault_clear(st, ix, m);
	return CSP_CMD_OK;
    }
    for (i = 1; i < argc; i++) {
	if ((m = fault_arg(argv[i], (i + 1 < argc) ? argv[i+1] : NULL, &n, &used)) < 0) {
	    csp_print_lit("no fault mode: ");
	    csp_print_str(argv[i]);
	    csp_println();
	    return CSP_CMD_ERROR;
	}
	if (csp_fault_set(st, ix, m, n) < 0) {
	    csp_print_lit("not an input of the program: ");
	    csp_print_str(argv[0]);
	    csp_println();
	    return CSP_CMD_ERROR;
	}
	i += used;
    }
    return CSP_CMD_OK;
}
#endif

// /live -- freeze the rules but keep I/O running: inputs keep sampling (watch
// sensors with /state) and outputs keep being driven (> Led=1 lights the pin) so
// you can poke at the hardware while the program logic stands still. /resume goes
// back to running the rules.
static int cmd_live(csp_rt_t* st, int argc, char* argv[])
{
    (void)argc; (void)argv;
    if (!st->started) {
	csp_print_line("not started -- /resume first");
	return CSP_CMD_OK;
    }
    st->live = 1;
    st->paused = 0;
    st->step_left = 0;          // a count left over from /step is not owed now
    csp_print_line("Live (rules frozen, I/O running -- poke away; /resume to run)");
    return CSP_CMD_OK;
}

// /resume -- continue execution. If the program was edited while paused, do one
// full rebuild first: the graph (reactive), leaf/device setup, and initial
// values -- so rules and declarations added while paused take effect.
static int cmd_resume(csp_rt_t* st, int argc, char* argv[])
{
    (void)argc; (void)argv;
    if (st->edited) {
	if (csp_rebuild(st) < 0) {   // say so: this used to fail silently
	    csp_print_lit("Cannot resume: ");
	    csp_print_error(st);
	    csp_println();
	    csp_print_line("(the code pool must hold the program AND its data --"
			   " see /memory, raise -m)");
	    csp_clr_error(st);
	    return CSP_CMD_ERROR;
	}
	csp_setup(st);
	st->edited = 0;
	csp_print_line("Resumed (rebuilt)");
    }
    else {
	csp_print_line("Resumed");
    }
    st->paused = 0;
    st->live = 0;
#if defined(CSP_HAVE_FIRED)
    csp_clock_held = 0;
#endif
    return CSP_CMD_OK;
}

// /clear -- drop all RAM patches so the firmware ROM baseline reappears.
// (RAM-added #states are not yet unwound -- see doc/ROM_RAM.md section 4.)
static int cmd_clear(csp_rt_t* st, int argc, char* argv[])
{
    index_t rom_rules;

    (void)argc; (void)argv;
    // Drop the disable bits of the rules that are about to disappear, or a rule
    // added later inherits a disable it never asked for. ROM rules keep theirs:
    // they are numbered 1..rom_rules and survive the clear.
    st->ps.nn   = CSP_BASE_NN(st);
    rom_rules = csp_n_rules(st);
    // bitset_clr expands its index twice -- no side effects in the argument.
    while (rom_rules < MAX_DIS_RULES) {
	bitset_clr(st->dis_rule, rom_rules);
	rom_rules++;
    }
    // Floor at the runtime boundary, not at rom_*: with no firmware image
    // rom_nd is 0 and State lives at decl 0, so a plain truncate dropped the
    // State variable and left the board unable to run any ungated rule.
    st->ps.nd   = CSP_BASE_ND(st);
    st->ps.strp = CSP_BASE_STRP(st);
    st->ps.nq   = 0;
    csp_str_recount(st);        // strp moved: handles must be recounted
    // Every line /undo could have taken back is gone. Marks left behind would
    // point above the cursors and the next /undo would push them back UP into
    // a pool that no longer holds what they described.
    st->undo_n = st->undo_head = st->undo_group = 0;
    csp_rebuild(st);
    csp_setup(st);
    csp_print_lit("Cleared RAM patches -- ROM restored");
    // The eeprom copy is untouched by a clear, so an E line is not gone, only
    // unloaded -- say so, because "cleared" reads like it is. The watermark drops
    // to zero either way: it measures what RAM holds, and RAM now holds nothing.
    if (st->ee_nn || st->ee_nd)
	csp_print_lit(" (eeprom copy kept, /load restores it)");
    csp_println();
    st->ee_nd = st->ee_nn = 0;
    return CSP_CMD_OK;
}

// --- /undo -------------------------------------------------------------------
//
// cmd_clear with a NEARER floor. Everything a typed line adds -- instructions,
// declarations, the names it introduced, anything it queued -- grows from a
// bump cursor, so taking the line back is putting the four cursors where they
// stood before it. No deletion, no gap to compact, and the string table is
// reclaimed with the rest because ps.strp is one of the four.
//
// The floor still cannot go below the ROM baseline: those lines are in flash
// and were never ours to take back. The ring simply runs out first.

#endif /* !CSP_REXEC_SLIM */

// Where the cursors stand right now.
void csp_undo_mark(csp_rt_t* st, csp_undo_t* s)
{
    s->nn   = st->ps.nn;
    s->nd   = st->ps.nd;
    s->strp = st->ps.strp;
    s->nq   = st->ps.nq;
}

// Keep the mark ONLY if the line actually appended something.
//
// #disable, a #param override and an assignment to an existing variable all
// edit in place and move no cursor. Pushing for those would make the next
// /undo withdraw some older line the user had stopped thinking about -- an
// undo that takes back a thing you did not just do is worse than none.
#if CSP_UNDO_DEPTH > 0
static void undo_put(csp_rt_t* st, const csp_undo_t* s)
{
    st->undo[st->undo_head] = *s;
    st->undo_head = (uint8_t)((st->undo_head + 1) % CSP_UNDO_DEPTH);
    if (st->undo_n < CSP_UNDO_DEPTH)
	st->undo_n++;
}
#endif

// Inside /undo begin..end the group's own mark stands for every line.
void csp_undo_push(csp_rt_t* st, const csp_undo_t* s)
{
#if CSP_UNDO_DEPTH > 0
    if (st->undo_group)
	return;
    if ((st->ps.nn == s->nn) && (st->ps.nd == s->nd) &&
	(st->ps.strp == s->strp) && (st->ps.nq == s->nq))
	return;
    undo_put(st, s);
#else
    (void)st; (void)s;
#endif
}

#if !defined(CSP_REXEC_SLIM)

#if CSP_UNDO_DEPTH > 0
// /undo begin: where the cursors stand now is ONE mark for the lines that
// follow, however many -- a patch sent from a host goes or stays whole.
// /undo end closes it; a group that appended nothing leaves no mark, so the
// next /undo does not take back an empty patch in place of a real line.
static int undo_group(csp_rt_t* st, int begin)
{
    if (begin) {
	csp_undo_t s;
	if (st->undo_group)
	    return CSP_CMD_ERROR;        // one group at a time
	csp_undo_mark(st, &s);
	undo_put(st, &s);
	st->undo_group = 1;
    }
    else {
	const csp_undo_t* s;
	if (!st->undo_group)
	    return CSP_CMD_ERROR;
	st->undo_group = 0;
	s = &st->undo[(st->undo_head + CSP_UNDO_DEPTH - 1) % CSP_UNDO_DEPTH];
	if ((st->ps.nn == s->nn) && (st->ps.nd == s->nd) &&
	    (st->ps.strp == s->strp) && (st->ps.nq == s->nq)) {
	    st->undo_head = (uint8_t)((st->undo_head + CSP_UNDO_DEPTH - 1) %
				      CSP_UNDO_DEPTH);
	    st->undo_n--;
	}
    }
    return CSP_CMD_OK;
}
#endif

static int cmd_undo(csp_rt_t* st, int argc, char* argv[])
{
#if CSP_UNDO_DEPTH > 0
    csp_undo_t s;
    index_t rules;
    int n = 1;
    int i;

    if ((argc == 1) && (ro_strcmp(argv[0], ros_begin) == 0))
	return undo_group(st, 1);
    if ((argc == 1) && (ro_strcmp(argv[0], ros_end) == 0))
	return undo_group(st, 0);
    // /undo inside a group takes the whole group back and closes it
    st->undo_group = 0;
    if (argc >= 1) {
	const char* p = argv[0];
	n = 0;
	while ((*p >= '0') && (*p <= '9'))
	    n = n * 10 + (*p++ - '0');
	if (*p != '\0' || n < 1)
	    return CSP_CMD_ERROR;         // "/undo two" is a typo, not a request
    }

    if (st->undo_n == 0) {
	csp_print_line("Nothing to take back");
	return CSP_CMD_OK;
    }
    // Asking for more than the ring holds takes back what it has and SAYS how
    // many, rather than refusing: the count is the thing being reported.
    if (n > (int)st->undo_n)
	n = (int)st->undo_n;

    // Walk back n marks. The OLDEST of them is where those lines began.
    for (i = 0; i < n; i++) {
	st->undo_head = (uint8_t)((st->undo_head + CSP_UNDO_DEPTH - 1) %
				  CSP_UNDO_DEPTH);
	st->undo_n--;
    }
    s = st->undo[st->undo_head];

    st->ps.nn = s.nn;
    // Same reason as /clear: drop the disable bits of the rules that are about
    // to disappear, or a rule added later inherits a disable it never asked
    // for. Counted AFTER nn moves, so it counts what survives.
    rules = csp_n_rules(st);
    while (rules < MAX_DIS_RULES) {
	bitset_clr(st->dis_rule, rules);
	rules++;
    }
    st->ps.nd   = s.nd;
    st->ps.strp = s.strp;
    st->ps.nq   = s.nq;
    csp_str_recount(st);        // strp rewound: handles must be recounted

    // The EEPROM watermark measures how much of the RAM patch has a saved copy.
    // RAM just shrank past it, so bring it down or /memory reports more backed
    // than exists. The stored image itself is untouched -- /load still brings
    // the withdrawn lines back, which is the escape hatch if the undo was the
    // mistake.
    if (st->ee_nd > st->ps.nd) st->ee_nd = st->ps.nd;
    if (st->ee_nn > st->ps.nn) st->ee_nn = st->ps.nn;

    csp_rebuild(st);
    csp_setup(st);

    csp_print_lit("Took back ");
    csp_print_int(n);
    if (n == 1)
	csp_print_line(" line");
    else
	csp_print_line(" lines");
    return CSP_CMD_OK;
#else
    (void)st; (void)argc; (void)argv;
    csp_print_line("This firmware was built without /undo");
    return CSP_CMD_OK;
#endif
}

// print v right-aligned in a field of width w (v assumed >= 0)
// int32_t, NOT int. On AVR an `int` is SIXTEEN bits, and the widest thing this
// prints is MAX_INSTRS -- 32768, one past what an int16 can hold. The truncation
// happened at the CALL, before this function saw anything, so /memory reported
// the instruction ceiling as `-32768` on a board whose ceiling was correct. It
// read as the bug that had just been fixed.
//
// csp_print_int already takes an ivalue_t, so nothing below had to change.
static void mem_int_r(int32_t v, int w)
{
    int n = 1;
    int32_t t = v;

    while (t >= 10) { n++; t /= 10; }
    while (n++ < w) csp_print_blank();
    csp_print_int(v);
}

static void mem_roname(rostring_t name)
{
    csp_print_lit("  ");
    csp_print_rojust(name, LJUST, 9);
}

// --- /save and /load -------------------------------------------------------
// Shared, so a board and the host say exactly the same thing. The backend is
// the platform part (csp_eeprom_* + csp_eeprom_name); the failure text comes
// from csp_print_error, like every other error the runtime reports.
static void cmd_eeprom_failed(csp_rt_t* st)
{
    csp_print_lit("Error: ");
    csp_print_error(st);
    csp_println();
    csp_clr_error(st);
}

static int cmd_save(csp_rt_t* st, int argc, char* argv[])
{
    (void)argc; (void)argv;
    if (csp_eeprom_save(st) < 0) {
	cmd_eeprom_failed(st);
	return CSP_CMD_ERROR;
    }
    csp_print_lit("Saved to ");
    csp_print_str(csp_eeprom_name());
    csp_print_lit(" (");
    csp_print_uint(st->ps.nd - st->rom_nd);
    csp_print_lit(" RAM decls, ");
    csp_print_uint(st->ps.nn - st->rom_nn);
    csp_print_lit(" RAM instrs, ");
    csp_print_uint((uvalue_t)csp_eeprom_size(st));
    csp_print_line(" bytes)");
    return CSP_CMD_OK;
}

static int cmd_load(csp_rt_t* st, int argc, char* argv[])
{
    (void)argc; (void)argv;
    if (csp_eeprom_load(st) < 0) {
	cmd_eeprom_failed(st);
	return CSP_CMD_ERROR;
    }
    // A load replaces the whole RAM patch, so the marks describe a pool that no
    // longer exists. Same reasoning as /clear.
    st->undo_n = st->undo_head = st->undo_group = 0;
    csp_setup(st);
    csp_print_lit("Loaded from ");
    csp_print_str(csp_eeprom_name());
    csp_print_lit(" (");
    csp_print_uint(st->ps.nd - st->rom_nd);
    csp_print_lit(" RAM decls, ");
    csp_print_uint(st->ps.nn - st->rom_nn);
    csp_print_line(" RAM instrs)");
    return CSP_CMD_OK;
}

// One /memory row: NAME  used  limit [ pct ]. `limit` < 0 means there is no
// ceiling -- the row is sized to whatever the program needs -- and prints "-".
// pct is only meaningful against a real limit.
static void mem_row(rostring_t name, uint32_t used, int32_t limit, int show_pct)
{
    mem_roname(name);
    mem_int_r((int32_t)used, 8);
    if (limit < 0) {
	int k;
	for (k = 1; k < 9; k++) csp_print_blank();
	csp_print_char('-');
    }
    else
	mem_int_r(limit, 9);
    if (show_pct && (limit > 0)) {
	mem_int_r((int32_t)((used * 100) / (uint32_t)limit), 5);
	csp_print_char('%');
    }
}

// Bytes handed out of the middle region. The bump cursor already knows exactly,
// alignment padding included -- no need to re-add up the individual tables and
// hope the sum tracks what was actually allocated.
// A flat "name  value" row for the RAM breakdown (no ceiling, no percent).
static void mem_val(rostring_t name, uint32_t v)
{
    mem_roname(name);
    mem_int_r((int32_t)v, 8);
    csp_println();
}

#endif /* !CSP_REXEC_SLIM */

NOINLINE static uint32_t csp_derived_bytes(csp_rt_t* st)
{
    return (uint32_t)(st->mid - st->mid_base);
}

// What CandySpeak itself costs the board's RAM, computed from our OWN structures
// so it means the same thing on host and target. The backend's ram_used() cannot
// answer this on the host: it measures the whole PROCESS (libc, stdio, the host's
// own oversized arena), so comparing that against a simulated -M is meaningless
// -- it read 338% of a mega for a program that fits. This is arena + state +
// derived. The stack is deliberately NOT in here: it is measured, not computed.
// /memory: what CandySpeak costs and what binds it. Three ceilings matter and
// they are different: the board's RAM, the code pool's byte budget (mem_fits),
// and the EEPROM -- code that will not fit the last cannot be saved, only tested.
// The category table below is counts, not bytes: decl/instr/string live in the
// RAM arrays (ROM stays in flash) so those show the RAM-patch usage; the rest are
// rebuilt whole into RAM arrays, so their counts include any ROM content.
// RAM nothing has yet: the system's, the model's, the derived tables', the
// line, the stack reserve and the RAM code all taken off the capacity.
static uint32_t code_bytes(csp_rt_t* st)
{
    return (uint32_t)((st->ps.nn - st->rom_nn) * sizeof(csp_instr_t) +
		      (st->ps.nd - st->rom_nd) * sizeof(csp_decl_t));
}

static uint32_t ram_free(csp_rt_t* st)
{
    uint32_t cap = csp_system_ram_capacity();
    uint32_t acc = csp_system_ram_used() + model_state() + csp_derived_bytes(st)
	+ st->line.buf_size + CSP_STACK_RESERVE + code_bytes(st);
    return (cap > acc) ? (cap - acc) : 0;
}

#if !defined(CSP_REXEC_SLIM)
static int cmd_memory(csp_rt_t* st, int argc, char* argv[])
{
    uint32_t used = code_bytes(st);
    (void)argc; (void)argv;

    // Where the board's RAM went. Since CandySpeak claims all free RAM, a
    // "used / total" line would always read 100% -- useless. What is worth seeing
    // is the OVERHEAD: what everything except your program's code costs, because
    // that is what decides how much is left to grow into, and what a linked
    // library actually costs you. These sum to capacity.
    //   system   Arduino core + libraries + startup + C++ globals (moves when you
    //            link CircuitPlayground, a CAN driver, ...)
    //   struct   the csp_rt_t runtime state
    //   buffers  CandySpeak's derived tables (view/heap/buf/graph/inq/pending/...)
    //   stack    reserved
    //   code     your program: instr + decl
    //   free     spare -- room for a bigger program or more data
    {
	uint32_t cap     = csp_system_ram_capacity();
	uint32_t sys     = csp_system_ram_used();
	uint32_t buffers = csp_derived_bytes(st);
	uint32_t freeram = ram_free(st);
	csp_print_lit("RAM ");
	csp_print_uint((uvalue_t)cap);
	csp_print_line(" total:");
	mem_val(ros_system,  sys);
	mem_val(ros_struct,  model_state());
	mem_roname(ros_buffers); mem_int_r((int32_t)buffers, 8);
	if (!st->started) csp_print_lit("   (allocated on /resume)");
	csp_println();
	// The REPL line buffer. Its own row because it is the one allocation whose
	// size is a user-visible LIMIT -- it says how long a line may be pasted.
	mem_val(ros_line,    st->line.buf_size);
	mem_val(ros_stack,   CSP_STACK_RESERVE);
#ifdef CSP_STACK_WATCH
	// Measured, not reserved: the closest the stack has come to the arena.
	// Small or negative means declarations are being overwritten. Diagnostic
	// build only (the `watch` target); a normal build shows just the reserve.
	mem_roname(ros_margin);
	if (csp_stack_low > 0x7fff)          // host: stack and arena never meet
	    csp_print_just("-", RJUST, 8);
	else
	    mem_int_r((int32_t)csp_stack_low, 8);
	csp_print_lit("  at ");
	csp_print_hex((uvalue_t)(uintptr_t)csp_stack_low_fn);
	csp_println();
#endif
	mem_val(ros_code,    (uint32_t)used);
	mem_val(ros_free,    freeram);
    }

    {
	uint32_t cap  = csp_eeprom_capacity();
	uint32_t need = (uint32_t)csp_eeprom_size(st);
	if (cap == CSP_EEPROM_NONE) {
	    mem_row(ros_EEPROM, need, 0, 0);
	    csp_print_lit("   ");
	    csp_print_lit("(NONE)");
	}
	else if (cap == CSP_EEPROM_UNBOUNDED) {
	    mem_row(ros_EEPROM, need, -1, 0);
	    csp_print_lit("   ");	    
	    csp_print_lit("(OK)");
	}
	else {
	    mem_row(ros_EEPROM, need, (int32_t)cap, 1);
	    csp_print_lit("   ");	    
	    if (need > cap)
		csp_print_lit("(FULL)");
	    else
		csp_print_lit("(OK)");
	}
	csp_println();
    }

    if (st->rom_nd || st->rom_nn || st->rom_strp) {
	csp_println();
	csp_print_lit("  ROM base   ");
	csp_print_int(st->rom_nd);   csp_print_lit(" decl, ");
	csp_print_int(st->rom_nn);   csp_print_lit(" instr, ");
	csp_print_int(st->rom_strp); csp_print_line(" str");
    }

    csp_println();
    mem_row(ros_instr,   st->ps.nn   - st->rom_nn,   MAX_INSTRS, 0);   csp_println();
    mem_row(ros_decl,    st->ps.nd   - st->rom_nd,   MAX_DECLS,  0);   csp_println();
    mem_row(ros_string,  st->ps.strp - st->rom_strp, MAX_STR_BUF, 0);  csp_println();
    // The row above is BYTES of the RAM buffer. This one is the count, and it
    // is the ceiling that actually binds: a decl's name field is NAMEID_BITS
    // wide, so a program gets 512 names however short they are. Shown as the
    // TOTAL, ROM plus RAM, because that is what the 512 covers -- unlike every
    // other row here, which measures the RAM patch against a per-target buffer.
    mem_row(ros_names,   st->ps.nstr, MAX_NAMEIDS, 0);          csp_println();
    // -1 = no fixed ceiling: both tables are sized to the program (csp_estimate)
    // and come out of the arena, so what limits them is the `pool` row below.
    mem_row(ros_objects, st->ps.nq,  -1, 0);                           csp_println();
    mem_row(ros_modules, st->nm,     -1, 0);                           csp_println();
    // Counted from the DECL_STATES blocks; no ceiling of its own -- what binds
    // is the declaration pool, which the rows above already report.
    mem_row(ros_states,  csp_num_states(st), -1, 0);                   csp_println();
    mem_row(ros_io,      st->nio,  -1, 0);                             csp_println();
    mem_row(ros_timers,  st->nt,   -1, 0);                             csp_println();
    mem_row(ros_buffers, st->nbuf, -1, 0);                             csp_println();
    return CSP_CMD_OK;
}

static int cmd_commit(csp_rt_t* st, int argc, char* argv[])
{
    (void)argv;
    csp_commit_values(st);
    csp_print_line("Committed");
    return CSP_CMD_OK;
}

// From a route -- a telnet session on `#route Net Rp` -- /quit ends the
// session, not the node: the connection is closed once the answer is out.
static int cmd_quit(csp_rt_t* st, int argc, char* argv[])
{
    (void)st; (void)argv;
    if (csp_con_remote()) {
	csp_con_hangup();
	return CSP_CMD_OK;
    }
    return CSP_CMD_QUIT;
}

void csp_cmd_help(void)
{
    cmd_help(NULL, 0, NULL);
}

static int cmd_latch(csp_rt_t* st, int argc, char* argv[])
{
    int latch = 0;
    if ((argc == 1) && (ro_strcmp(argv[0], ros_on) == 0))
	latch = 1;
    else if ((argc == 1) && (ro_strcmp(argv[0], ros_off) == 0))
	latch = 0;
    else
	return CSP_CMD_ERROR;
    csp_set_latch(st, latch);
    return CSP_CMD_OK;
}

#endif /* !CSP_REXEC_SLIM */

// dispatch cmd, note that cmd is written to!
int csp_cmd_dispatch(csp_rt_t* st, char* cmd)
{
    char* ptr = cmd;
    const csp_cmd_t* c;
    int namelen;
    char* argv[MAX_ARGV];
    int argc = 0;
    
    // Skip command name to find args
    while (*ptr && !ISBLANK(*ptr)) ptr++;
    namelen = ptr - cmd;
    while (ISBLANK(*ptr)) ptr++;
    
    while((*ptr) && (argc < MAX_ARGV)) {
	// advance ptr to next arg
	char *arg = ptr;
	while (*ptr && !ISBLANK(*ptr)) ptr++;
	if (*ptr) *ptr++ = '\0';
	while (ISBLANK(*ptr)) ptr++;
	argv[argc++] = arg;
    }
    argv[argc] = NULL;
    for (c = builtin_cmds; c->name; c++) {
	// c->name is in flash: compare and index it segment-aware.
	if ((ro_strncmp(cmd, c->name, namelen) == 0) &&
	    (ro_byte((const uint8_t*)c->name + namelen) == '\0')) {
	    return c->fn(st, argc, argv);
	}
    }
    return CSP_CMD_NOTFOUND;
}

#if defined(CSP_HAVE_COMPILER)
// Process immediate expression (> expr or > var = expr)
static int csp_process_immediate(csp_rt_t* st, char* line)
{
    token_t tv[MAX_LINE_TOKENS];
    size_t num = MAX_LINE_TOKENS;
    reg_allocator_t* saved_ap;
    rentry_t result;

    if (!st->started) {   // -b before /resume: value slots not allocated yet
	csp_print_line("not started -- /resume to allocate and run");
	return -1;
    }

    if (csp_scan_line(st, line, tv, &num) < 0) {
	csp_print_line("Scan error");
	return -1;
    }
    if (num == 0 || tv[0].t == NEWLINE)
	return 0;

    saved_ap = st->cs->ap;
    st->cs->ap = NULL;
    st->cs->ev = 1; // eval variables during (compile)
    if (!csp_parse_expr(st, tv, &num, &result)) {
	st->cs->ap = saved_ap;
	csp_print_lit("Error: ");
	csp_print_error(st);
	csp_println();
	csp_clr_error(st);
	return -1;
    }
    st->cs->ap = saved_ap;
    st->cs->ev = 0;

    if (result.I)
	csp_print_value(st, result.vt, result.val);
    else if (result.ix != BAD_INDEX) {
	// result.ix may still name an object (`> safe.State`). Nothing was
	// emitted, so there is no OP_SETO to do this -- bind it here instead.
	unsigned m = XOBJ(result.ix);
	uint8_t  save_cur   = st->cur;
	index_t  save_cbase = st->cbase;
	if ((m != XOBJ_GLOBAL) && (m != XOBJ_CURRENT))
	    csp_ctx_set(st, m);
	csp_print_value(st, result.vt,
			csp_value(st, MAKE_INDEX(m ? CURRENT : GLOBAL,
						 XIDX(result.ix))));
	st->cur   = save_cur;
	st->cbase = save_cbase;
    }
    else
	csp_print_lit("NONE");
    csp_println();
    return 0;
}

#if defined(CSP_HAVE_IMPORT)
// #import: port/csp_linux.c has the files and replaces this. A host program
// that links the REPL without that port has nothing to read them from. Here,
// beside its only caller, and not in csp_transport.c: tests link that file
// without the runtime, and this needs csp_set_error.
__attribute__((weak)) int csp_import_run(csp_rt_t* st)
{
    st->cs->imp_pending = 0;
    csp_set_error(st, ERR_NO_IMPORT);
    return -1;
}
#endif

// Process persistent definition (# declaration or rule)
static int csp_process_persistent(csp_rt_t* st, char* line)
{
    csp_pmark_t pm;
    index_t nd0 = st->ps.nd;
    index_t nn0 = st->ps.nn;

    csp_pstate_save(st, &pm);
    if (csp_parse(st, line) < 0) {
	csp_print_lit("Error: ");
	csp_print_error(st);
	csp_println();
	csp_clr_error(st);
	// Rewind. Inside an unclosed module the whole module goes: otherwise
	// mdef stays set with no #end in sight and every following line is
	// swallowed by a module that can never be closed.
	if (st->cs->mdef != BAD_INDEX) {
	    csp_pstate_restore(st, &st->cs->mod_mark);
	    csp_print_line("Module aborted");
	}
	else
	    csp_pstate_restore(st, &pm);
	return -1;
    }
#if defined(CSP_HAVE_IMPORT)
    // `#import` at the prompt: the line only asked; load it now that csp_parse
    // is done. -2 means a line inside the file failed and has said so.
    if (st->cs->imp_pending) {
	int r = csp_import_run(st);
	if (r < 0) {
	    if (r == -1) {
		csp_print_lit("Error: ");
		csp_print_error(st);
		csp_println();
	    }
	    csp_clr_error(st);
	    return -1;
	}
    }
#endif
    // A new declaration grows the leaf space, so once started we must re-run
    // rt_start now to keep view/dset/buf/heap sized to it (a stale, too-small
    // view would be read out of bounds). Values re-init as they always do on a
    // declaration.
    if ((st->ps.nd != nd0) && st->started && !st->paused) {
	// The rebuild is where a declaration that does not FIT shows up: parsing
	// only writes the declaration, and whether the derived tables still go in
	// the arena is not known until they are laid out. So its result has to be
	// checked here -- it used to be discarded, and the line was answered "OK"
	// while the runtime was left with no tables at all.
	if (csp_rebuild(st) < 0) {
	    csp_print_lit("Error: ");
	    csp_print_error(st);
	    csp_println();
	    csp_clr_error(st);
	    // Put the program back the way it was and lay it out again, so the
	    // declaration that did not fit costs nothing: the previous layout is
	    // known to have fitted, so this rebuild is the one that just worked.
	    csp_pstate_restore(st, &pm);
	    csp_rebuild(st);
	    csp_setup(st);
	    return -1;
	}
	csp_setup(st);
    }
    else {
	// Any other add -- rule-only, paused, live, or before /resume. Mark it
	// and let the rebuild happen where it is safe: /resume, or the top of
	// the next cycle. A rule-only add used to skip this entirely, which left
	// the new rule without graph edges: reactively it never fired.
	// A line that emitted nothing -- #disable, #enable -- leaves the
	// program as it was, and a rebuild would start it over: that one says
	// for itself what it needs (csp_parse_disable).
	if (st->ps.nn != nn0)
	    st->edited = 1;
    }
    csp_print_line("OK");
    return 0;
}

// A bare line is a persistent RULE if it has a top-level assignment '=' or a
// A line that grew the code past the derived tables leaves them void, and the
// rebuild that would move them happens at the top of a CYCLE. A paused session
// has none -- so /state and /list would read tables the line just wrote over,
// which is how a paused edit came back as names and values mixed together.
//
// So the line settles its own damage before returning. Nothing else in the REPL
// has to know.
static void mid_settle(csp_rt_t* st)
{
    if (st->mid_stale && st->started)
	csp_rebuild(st);
}

// '?' guard, an immediate query otherwise. This is the token-level test
// "any EQ or QUEST" done as a char scan, so csp_process_line needs no token_t
// tv[24] of its own one frame above csp_parse's.
//
// The subtlety a raw '=' scan misses: '=' also appears in ==, <=, >=, != (all
// comparisons, NOT assignment) and those must NOT flag a rule. So '=' counts
// only when it is a LONE '=' -- neither preceded by = < > ! nor followed by =.
// Strings and // comments are skipped so a literal `print("a=b")` is a query.
// RIMP '<-' contains no '=' and no '?', so `ra <- fa` classifies as a query
// exactly as the old EQ/QUEST token test did -- behaviour preserved.
static int line_is_rule(const char* line)
{
    const char* s = line;
    int in_str = 0;

    for (; *s; s++) {
	if (in_str) {
	    if (*s == '\\' && s[1]) s++;      // skip an escaped char
	    else if (*s == '"') in_str = 0;
	    continue;
	}
	if (*s == '"') { in_str = 1; continue; }
	if (*s == '/' && s[1] == '/') break;  // rest is a comment
	if (*s == '?') return 1;              // QUEST -- a guard
	if (*s == '=') {
	    char p = (s > line) ? s[-1] : 0;
	    if (p != '=' && p != '<' && p != '>' && p != '!' && s[1] != '=')
		return 1;                     // a lone '=' -- assignment
	}
    }
    return 0;
}

// IS A BLOCK OPEN? A bare expression at the prompt is a query -- run it once,
// show the answer -- but the same line inside a `#module`, an `#in` or a
// `#when` is the block's BODY. Evaluating it once there prints at the wrong
// time and leaves the block empty, which is the shape a program comes back in
// after /save: the rules the user typed are simply not there.
//
// The nesting is already tracked, one field per kind, because each of the three
// needs it for its own `#end`. Reading them here costs nothing and is the only
// place the answer differs from line_is_rule's character scan.
static int in_open_block(csp_rt_t* st)
{
    if (st->cs == NULL)
	return 0;
    return (st->cs->mdef != BAD_INDEX) ||    /* #module */
	   (st->cs->sdef != -1) ||           /* #in      */
	   (st->cs->blk_depth > 0);          /* #in/#when */
}

#endif /* CSP_HAVE_COMPILER */

#if !defined(CSP_REXEC_SLIM)
// A LINE THAT CAME IN A TEXT MESSAGE may read, and may set a #param -- the
// knobs a program has chosen to expose, which /save keeps -- and nothing else.
// No command (`/clear` from a stolen phone), no declaration, no rule: the
// program on the node is not editable from outside, only tunable.
//
//   TinC                  an expression: allowed
//   > println("in ", T)   an immediate with no store: allowed
//   > R1On = 1            a store to a #param: allowed
//   > Status = 1          a store to a #variable declared `in`: allowed
//   > Rel1 = 0            a store to anything else: refused
//   Rel1 = 0 ? X          a rule: refused
//
// Checked on the TEXT, before the parser: a refusal must not depend on what
// the parser would have made of it.
// The declaration a `> Name = ...` line stores to, or BAD_INDEX when the line
// is not a store at all (a read, or an immediate with no `=`).
static index_t sms_store_target(csp_rt_t* st, const char* p, int* is_store)
{
    tstr_t name;

    *is_store = 0;
    while (*p == ' ') p++;
    name.ptr = (char*)p;
    while (((*p >= 'A') && (*p <= 'Z')) || ((*p >= 'a') && (*p <= 'z')) ||
	   ((*p >= '0') && (*p <= '9')) || (*p == '_'))
	p++;
    name.len = (int)(p - name.ptr);
    while (*p == ' ') p++;
    if ((*p != '=') || (p[1] == '='))
	return BAD_INDEX;                      // not a store: a read
    *is_store = 1;
    if (name.len == 0)
	return BAD_INDEX;
    return csp_lookup_decl(st, &name);
}

static int sms_store_ok(csp_rt_t* st, const char* p)
{
    int is_store;
    index_t ix = sms_store_target(st, p, &is_store);

    if (!is_store)
	return 1;                              // a read
    if (ix == BAD_INDEX)
	return 0;
    // A #param -- a knob the program exposes -- or a #variable declared `in`:
    // one the program says is set from outside, such as a command flag
    // (`#variable Status:1 in = 0`, cleared again by a rule).
    if (decl(st, INDEX(ix), type) == DECL_CONSTANT)
	return decl(st, INDEX(ix), local);
    if (decl(st, INDEX(ix), type) == DECL_VARIABLE)
	return (decl(st, INDEX(ix), dir) & DIR_IN) != 0;
    return 0;
}

static int sms_line_ok(csp_rt_t* st, const char* p)
{
    const char* q;

    while (*p == ' ') p++;
    if ((*p == '/') || (*p == '#'))
	return 0;
    if (*p == '>')
	return sms_store_ok(st, p + 1);
    // A bare line is a rule if it stores or is guarded, and an expression
    // otherwise. `=` alone stores; `==`, `!=`, `<=` and `>=` compare.
    for (q = p; *q; q++) {
	if ((*q == '?') || ((q[0] == '<') && (q[1] == '-')))
	    return 0;
	if ((*q == '=') && (q[1] != '=') &&
	    ((q == p) || ((q[-1] != '=') && (q[-1] != '!') &&
			  (q[-1] != '<') && (q[-1] != '>'))))
	    return 0;
    }
    return 1;
}

// A store to a #variable declared `in` is a COMMAND, and what it sets off
// says so itself -- `> Status = 1` is answered by the report. Its own echo
// ("1") would only arrive first, so it stays on the console. A store to a
// #param is a SETTING, and its echo is the confirmation worth sending.
static int sms_is_command(csp_rt_t* st, const char* p)
{
    int is_store;
    index_t ix;

    while (*p == ' ') p++;
    if (*p != '>')
	return 0;
    ix = sms_store_target(st, p + 1, &is_store);
    return is_store && (ix != BAD_INDEX) &&
	(decl(st, INDEX(ix), type) == DECL_VARIABLE) &&
	(decl(st, INDEX(ix), dir) & DIR_IN);
}

static int process_sms_line(csp_rt_t* st, char* line)
{
    int r = CSP_CMD_OK;

    st->line.from_sms = 0;                     // the recursion below is plain
    // The answer's context is opened even when it stays empty: that is what
    // takes this message's sender off the transport's list, so the NEXT
    // answer goes to the next sender. An empty answer sends nothing.
    csp_con_ctx(CON_CTX_SMS);
    if (!sms_line_ok(st, line))
	csp_print_line("denied");
    else if (sms_is_command(st, line)) {
	csp_con_ctx(CON_CTX_LOCAL);            // the echo: console only
	r = csp_process_line(st, line);
    }
    else
	r = csp_process_line(st, line);
    csp_con_ctx(CON_CTX_LOCAL);
    return r;
}

#endif /* !CSP_REXEC_SLIM */

int csp_process_line(csp_rt_t* st, char* line)
{
    int len;

#if !defined(CSP_REXEC_SLIM)
    if (st->line.from_sms && (line == st->line.buf))
	return process_sms_line(st, line);
#endif

    // NO ERROR SURVIVES INTO THE NEXT LINE.
    //
    // csp_set_error keeps the FIRST error, so one left set by something outside
    // the REPL -- a boot-time eeprom load that found nothing, say -- is carried
    // forward forever. And it does not merely mislabel the next complaint:
    // csp_parse_variable opens with `if (st->ps.err != ERR_OK) return -1;`, so a
    // stale error makes every declaration fail at the guard, before the parser
    // has looked at anything. `#variable n = 10` did nothing and said nothing,
    // and the line after it reported "cannot load from eeprom".
    //
    // A line reports its own errors before it returns, so there is never
    // anything here worth carrying. Clearing at the START rather than the end is
    // what makes that true no matter who set it or when.
    csp_clr_error(st);

    // Skip leading whitespace
    while (*line && (*line == ' ' || *line == '\t')) line++;
    if (*line == '\0' || *line == '\n')
	return CSP_CMD_OK;
    // Remove trailing newline
    len = strlen(line);
    if (len > 0 && line[len-1] == '\n') line[len-1] = '\0';

    // BEFORE the comment test and before the '/' test: in upgrade mode every
    // line is data, including one that starts with a slash. Routing it here
    // rather than inside the command dispatcher is what keeps a hex line
    // beginning "2f2f" from being read as a comment.
#if defined(CSP_HAVE_FLASH)
    if (csp_upgrade_line(st, line))
	return CSP_CMD_OK;
#endif
    if (csp_patch_line(st, line))
	return CSP_CMD_OK;

    // A comment line is source, not a command -- `//` matched the '/' test below
    // and every header line of a pasted .csp file came back as "Unknown command:
    // // This example ...". Pasting a source file is the whole point of the
    // prompt, so a line that is nothing but a comment does nothing, quietly.
    // Trailing comments need no help: the tokenizer already drops them.
    if ((line[0] == '/') && (line[1] == '/'))
	return CSP_CMD_OK;

    if (*line == '/') {
	// Command
	int r = csp_cmd_dispatch(st, line + 1);
	if (r == CSP_CMD_NOTFOUND) {
#if defined(CSP_REXEC_SLIM)
	    re_say(RE_UNKNOWN);
#else
	    csp_print_lit("Unknown command: ");
	    csp_print_str(line);
	    csp_print_line(" (try /help)");
#endif
	}
	return r;
    }
#if !defined(CSP_HAVE_COMPILER)
    // A rexec node: commands only. Its program comes as an image or as a
    // patch the host compiled against it (./cs node patch) -- never as source.
    re_say(RE_NO_COMPILER);
    return CSP_CMD_OK;
#else
    else if (*line == '#') {
	// Persistent definition. Marked for /undo -- csp_undo_push keeps the
	// mark only if the line actually appended, so `#disable 4` (which edits
	// in place) leaves the history alone.
	csp_undo_t s;
	csp_undo_mark(st, &s);
	csp_process_persistent(st, line);
	csp_undo_push(st, &s);
	mid_settle(st);
	return CSP_CMD_OK;
    }
    else if (*line == '>') {
	// Immediate expression
	csp_process_immediate(st, line + 1);
	mid_settle(st);
	return CSP_CMD_OK;
    }
    else {
	// Bare line: a persistent rule (stored, captured by /save) if it either
	// assigns (top-level '=') or carries a '?' guard -- e.g. a bare action
	// like `println("hi") ? Idx==1`, which has no '=' at all. A plain
	// expression (a query) has neither and is evaluated once.
	//
	// ...UNLESS a block is open, in which case the line belongs to the block
	// whatever it looks like. `println("hi")` is a query at the prompt and a
	// rule inside a #when, and the difference is the nesting, not the text.
	//
	// Classified by line_is_rule (a char scan) rather than a full tokenize:
	// this frame sits directly above csp_parse's own token_t tv[24], and a
	// second tv[24] here was 144 bytes of the deep-path stack for nothing --
	// it was scanned only to look for EQ/QUEST and then thrown away.
	if (line_is_rule(line) || in_open_block(st)) {
	    csp_undo_t s;
	    csp_undo_mark(st, &s);
	    csp_process_persistent(st, line);
	    csp_undo_push(st, &s);
	}
	else
	    csp_process_immediate(st, line);
	mid_settle(st);
	return CSP_CMD_OK;
    }
#endif
}

// ============================================================
// Line input handling (shared between platforms)
// ============================================================

#endif /* CSP_HAVE_CONSOLE */
