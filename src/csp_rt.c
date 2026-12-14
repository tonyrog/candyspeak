// CandySpeak runtime
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "csp.h"
#include "csp_reply.h"   // CSP_NV_*: how a value travels by name
#include "csp_words.h"
#include "csp_strings.h"   // shared RODATA strings (generated from strings.tab)
#include "csp_parse.h"
#include "csp_tok.h"
#include "csp_compile.h"
#include "csp_print.h"
#include "csp_bits.h"
#include "csp_part.h"    // .part bit layout inside a value slot (see tests/part_layout.c)
#if defined(CSP_HAVE_FLASH)
#include "csp_flash.h"   // the application slots, for an image to boot from
#endif
#ifdef DEBUG
#include "csp_dump.h"
#include <stdio.h>
extern int debug;
#endif
#ifdef CSP_FAULTS
#include <stdio.h>       // snprintf: a fault's word, host only
#endif

#define CAT_HELPER2(x,y) x ## y
#define CAT2(x,y) CAT_HELPER2(x,y)

// an integer as a truth value: 1 if y != 0, 0 otherwise
#define BOOL(y) ((y)!=0)

// Every type a memory instruction can name has a letter. The table used to
// stop at DECL_FIELD, so a #buffer or a view read past its end and the dump
// printed {,10} or {?,17} -- which is not an Erlang term, and stopped
// utils/csp_to_c.erl reading the dump at all.
static const char tag_tab[] RODATA = {
    [DECL_OBJECT] = 'q',
    [DECL_MODULE] = 'm',
    [DECL_CONSTANT] = 'c',
    [DECL_VARIABLE] = 'v',
    [DECL_DIGITAL] = 'd',
    [DECL_ANALOG] = 'a',
    [DECL_TIMER] = 't',
    [DECL_FIELD] = 'f',
    [DECL_BUFFER] = 'b',
    [DECL_VIEW] = 'w',
    [DECL_ROUTE] = 'r',
};

// Maybe generate


// csp_buf_or_flags and csp_buf_and_flags are WORDS now, and they take the
// buffer INDEX: every caller derived its pointer from an index it already
// had, and a pointer is the one thing micro-csp cannot hold.
uint8_t* buf_heap_din_ptr(csp_rt_t* st, csp_buf_t* bp)
{
    return st->heap[DIN] + csp_buf_get_hp(bp);
}

uint8_t* buf_heap_dout_ptr(csp_rt_t* st, csp_buf_t* bp)
{
    return st->heap[DOUT] + csp_buf_get_hp(bp);
}

// --- stack watch ------------------------------------------------------------
// Declarations grow DOWN from the arena top; the stack grows DOWN from RAMEND
// toward the very same address. Nothing enforces a gap between them, and when
// they met the newest declarations were silently overwritten (see TODO). So
// measure the thing that actually matters -- not how deep the stack is, but how
// close it got to the arena -- and keep the WORST value ever seen.
//
// A negative low-water mark means the stack has already been inside the
// declarations. CSP_STACK_RESERVE is only the guess made at boot; this is the
// measurement.
// Diagnostic-only: gated behind CSP_STACK_WATCH so a normal build carries none
// of it (the csp_stack_mark() calls compile to nothing -- see csp.h). Enable via
// the `watch` make target. csp_stack_mark measures how close the stack has come
// to the arena; the -finstrument hooks below find the deepest function.
#ifdef CSP_STACK_WATCH
char* csp_arena_top = NULL;      // set by csp_mem_init
long  csp_stack_low = 0x7fffffffL;
void* csp_stack_low_fn = NULL;   // the function that set the record

void csp_stack_mark(void)
    __attribute__((no_instrument_function));

void csp_stack_mark(void)
{
    char probe;
    long m;
    if (csp_arena_top == NULL)
	return;
    m = (long)(&probe - csp_arena_top);
    if (m < csp_stack_low)
	csp_stack_low = m;
}

// Built with -finstrument-functions, gcc calls these on EVERY function entry
// and exit -- so the deepest point is found by measurement instead of by
// guessing where to put a probe. Costs a call pair per function. Both must
// carry no_instrument_function or they recurse.
//
//   make -f Makefile.board BOARD=mega watch
void __cyg_profile_func_enter(void* fn, void* call)
    __attribute__((no_instrument_function));
void __cyg_profile_func_exit(void* fn, void* call)
    __attribute__((no_instrument_function));

// Records WHICH function was entered at the deepest point. Print it with
// /memory and resolve it with:  avr-nm -C <elf> | sort | grep -i <addr>
// Note avr-gcc reports fn as a BYTE address; nm prints byte addresses too, so
// they compare directly.
// THE LAST FUNCTION ENTERED, kept across a reset.
//
// An AVR that faults does not stop, it runs to address 0 and starts over -- and
// there is no debugger, no exception vector and no stack to walk afterwards.
// But RAM SURVIVES a reset: only .bss is cleared, by the crt, and `.noinit` is
// not. So the one thing worth having is written down before the crash and read
// back after it.
//
// The magic word is what tells a boot after a CRASH from the first boot after
// power-up, where these bytes are whatever the RAM happened to hold.
//
// Diagnostic build only (`make ... watch`), like everything else in here.
CSP_NOINIT void* csp_crash_ring[CSP_CRASH_TRACE];
CSP_NOINIT uint8_t csp_crash_dir[CSP_CRASH_TRACE];
CSP_NOINIT uint8_t csp_crash_at;

// ENTERS AND EXITS BOTH, and the exits are the point.
//
// A fault on the way OUT of a call is a corrupted return address, and enters
// alone cannot show it: the trace ends at some leaf that returned perfectly
// well. With exits recorded, the last unmatched ENTER names the frame whose
// return never happened.
static void csp_crash_note(void* fn, uint8_t enter)
    __attribute__((no_instrument_function));

static void csp_crash_note(void* fn, uint8_t enter)
{
    csp_crash_ring[csp_crash_at] = fn;
    csp_crash_dir[csp_crash_at] = enter;
    csp_crash_at = (uint8_t)((csp_crash_at + 1) % CSP_CRASH_TRACE);
}
CSP_NOINIT uint16_t csp_crash_magic;

void __cyg_profile_func_enter(void* fn, void* call)
{
    char probe;
    long m;
    (void)call;
    csp_crash_note(fn, 1);
    if (csp_arena_top == NULL)
	return;
    m = (long)(&probe - csp_arena_top);
    if (m < csp_stack_low) {
	csp_stack_low = m;
	csp_stack_low_fn = fn;
    }
}

void __cyg_profile_func_exit(void* fn, void* call)
{
    (void)call;
    csp_crash_note(fn, 0);
}
#endif

NOINLINE int ro_strlen(rostring_t s)
{
    int n = 0;
    if (s) while (ro_byte((const uint8_t*)s + n)) n++;
    return n;
}

NOINLINE int ro_strncmp(const char* a, rostring_t b, int n)
{
    int i;
    for (i = 0; i < n; i++) {
	uint8_t cb = ro_byte((const uint8_t*)b + i);
	uint8_t ca = (uint8_t)a[i];
	if (ca != cb) return (int)ca - (int)cb;
	if (cb == 0) return 0;          // both ended here
    }
    return 0;
}

NOINLINE int ro_strcmp(const char* a, rostring_t b)
{
    rochar* bp = (rochar*)b;
    uint8_t ca, cb;
    do {
	ca = *a++;
	cb = ro_byte(bp++);
	if (ca != cb) return (int)ca - (int)cb;
    } while(cb);
    return 0;
}

NOINLINE int ro_strcpy(char* dst, rostring_t src, int max)
{
    rochar* sp = (rochar*)src;
    int n = 0;
    uint8_t c;
    while ((n < max-1) && (c = ro_byte(sp+n)) != 0)
	dst[n++] = (char)c;
    dst[n] = '\0';
    return n;
}


// The firmware ROM image lives in rom.c, which every build links exactly once
// (an empty default rom.c provides zero-sized stubs when no program is baked
// in). These are plain externs -- NOT weak fallbacks defined here: a weak
// definition in this TU would be bound locally by csp_load_rom and let
// -fdata-sections/--gc-sections drop the strong rom.c copy, so the firmware
// would boot with an empty ROM. rom_n_edg > 0 means the ROM carries its own
// precomputed reactive graph (ROM decl -> ROM rules), consumed by
// csp_enq_elist alongside the runtime RAM graph. Emitted by csp -C -r.
// The firmware's default image, as one descriptor (csp_image_t). The seven
// tables are still separate symbols in rom.c -- rom_image just names them
// together, so nothing below the loader has to know what an image is called.
// The counts and integrity live in the image's header (see csp_image_header_t).
// n_edg > 0 means the image carries its own precomputed reactive graph (emitted
// by csp -C -r). Present in the empty rom.c too (all zero). Read via ro_header
// so a PROGMEM header on AVR is copied out, never dereferenced in place.

// The ROM CRC is a byte-CRC over the RAW flash image (str, decls, instrs,
// states, sizes). That is only reproducible between the host generator and the
// AVR runtime because both are LITTLE-ENDIAN: a big-endian machine packs the
// same bitfields MSB-first (measured: arm-BE decl `05 aa 8f e5` vs LE
// `41 55 e3 57`), so a CRC baked on a BE host would never match an LE target,
// and the board would reject its own ROM. If CandySpeak is ever built on a
// big-endian host, or ported to a big-endian target, this assert fires and the
// fix is canonical field-by-field serialization instead of a raw byte-CRC.
#if defined(__BYTE_ORDER__)
CSP_STATIC_ASSERT(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
    "ROM/EEPROM byte-CRC assumes little-endian; a big-endian host or target "
    "needs canonical field serialization");
#endif


#if defined(__AVR__)
// The one definition -- see the declaration in csp.h for why this is not a
// static inline like the other ro_* record readers.
csp_image_header_t ro_header(const csp_image_header_t* p)
{
    csp_image_header_t h;
    memcpy_P(&h, p, sizeof(h));
    return h;
}

csp_image_ref_t ro_ref(const csp_image_ref_t* p)
{
    csp_image_ref_t v;
    memcpy_P(&v, p, sizeof(v));
    return v;
}
#endif

// Segment-aware reads (see csp.h). NOINLINE keeps the flash-copy in one place
// instead of expanding it at every decl()/instr() call site.

// A decl by POINTER (see csp.h). The RAM half is the whole point: with no ROM
// bound -- every board that boots a bare runtime -- this is pure address
// arithmetic and nothing is copied at all, where csp_get_decl copied eight
// bytes into a return value that each caller then spilled to its frame.
NOINLINE const csp_decl_t* csp_decl_ref(csp_rt_t* st, index_t i)
{
    index_t key;
#if CSP_DCACHE_N > 1
    uint8_t k;
#endif

    if (i >= st->rom_nd)
	return &st->ram_decl[st->rom_nd - i];   // RAM decls grow down
    key = (index_t)(i + 1);                     // 0 is the empty slot
#if CSP_DCACHE_N > 1
    for (k = 0; k < CSP_DCACHE_N; k++)
	if (st->dcache_key[k] == key)
	    return &st->dcache[k];
    k = st->dcache_next;
    st->dcache_next = (uint8_t)((k + 1 == CSP_DCACHE_N) ? 0 : k + 1);
    ro_copy_decl(&st->rom_p.decl[i], &st->dcache[k]);
    st->dcache_key[k] = key;
    return &st->dcache[k];
#else
    if (st->dcache_key[0] != key) {
	ro_copy_decl(&st->rom_p.decl[i], &st->dcache[0]);
	st->dcache_key[0] = key;
    }
    return &st->dcache[0];
#endif
}

// LOAD, not "get by value". A record comes back through a caller's buffer so
// the copy is one the caller can see and, later, elide -- a by-value return
// leaves that to whatever the compiler felt like doing that day.
// A declaration's start value as the node holds it: a float's is IEEE bits in
// the declaration (ROM format 23), whatever this node's float is.
value_t decl_init(const csp_decl_t* d, value_t v)
{
    if (CSP_MASK(csp_decl_get_vt(d), TYPE_BITS) == V_FLOAT)
	v.f = fv_from_ieee(v.u);
    return v;
}

NOINLINE void csp_load_decl(csp_rt_t* st, index_t i, csp_decl_t* dst)
{
    if (i < st->rom_nd)
	ro_copy_decl(&st->rom_p.decl[i], dst);
    else
	// memcpy(dst, &st->ram_decl[st->rom_nd - i], sizeof(csp_decl_t));
	// RAM decls grow down (see ram_decl_at)
        memcpy(dst, &st->ram_decl[st->rom_nd - i], sizeof(csp_decl_t));
}

NOINLINE void csp_load_instr(csp_rt_t* st, index_t n, csp_instr_t* dst)
{
    if (n < st->rom_nn)
	ro_copy_instr(&st->rom_p.instr[n], dst);
    else
	memcpy(dst, &st->ram_instr[n - st->rom_nn], sizeof(csp_instr_t));
}

// ro_byte: tag_tab is RODATA. Read as data on AVR it hands back whatever is at
// that address in RAM -- which is why every line of /list on a mega came back
// tagged `F` instead of `R`. One character, in the one column that says what
// kind of declaration you are looking at.
const char csp_tag(csp_rt_t* st, index_t n)
{
    return (char)ro_byte((const uint8_t*)&tag_tab[decl(st,INDEX(n),type)]);
}

static rostring_t const pindir_tab[] RODATA = {
    [DIR_NONE] = ros_none,
    [DIR_IN]   = ros_in,
    [DIR_OUT]  = ros_out,
    [DIR_INOUT]  = ros_inout
};

rostring_t csp_fmt_pindir(uint8_t dir)
{
    return ro_ptr(&pindir_tab[dir&0x3]);
}

rostring_t csp_fmt_pull(csp_rt_t* st, int ix)
{
    csp_decl_t d;
    csp_load_decl(st, ix, &d);
    if (csp_decl_get_di_pullup(&d))
	return ros_pullup;
    else if (csp_decl_get_di_pulldown(&d))
	return ros_pulldown;
    else
	return ros_undefined;  // floating
}

rostring_t csp_fmt_pwm(csp_rt_t* st, int ix)
{
    if (decl(st, ix, an_pwm))
	return ros_pwm;
    else
	return ros_undefined;
}

static rostring_t const vtype_tab[] RODATA = {
    [V_VOID] = ros_void,
    [V_INTEGER] = ros_integer,
    [V_UNSIGNED] = ros_unsigned,
    [V_FLOAT] = ros_float,
    [V_STRING] = ros_string,
    [V_INDEX] = ros_index,
    [V_NUMBER] = ros_number,
    [V_ANY] = ros_any,
    [V_DIGITAL] = ros_digital,
    [V_ANALOG] = ros_analog,
    [V_TIMER] = ros_timer,
    [V_FIELD] = ros_field,
    [V_EDGE] = ros_edge,
};

rostring_t csp_fmt_vtype(vtype_t vt)
{
    return (rostring_t) ro_ptr(&vtype_tab[vt & 0xf]);
}

static rostring_t  const endian_tab[] RODATA = {
    [E_NATIVE] = ros_native,
    [E_LITTLE] = ros_little,
    [E_BIG] = ros_big,
    [0x3] = ros_undefined
};

rostring_t csp_fmt_endian(vendian_t et)
{
    return (rostring_t)ro_ptr(&endian_tab[et&0x3]);   // RODATA: see csp_tag
}


#define ify(x) #x
#define stringify(x) ify(x)

// Error texts live in strings.tab (s_err_*), so they are in FLASH like every
// other string in that table instead of being RAM literals. static on purpose:
// the returned format is only meaningful to csp_print_error, and handing it to
// printf/csp_print_str reads the wrong address space on AVR.

static rostring_t  const err_tab[] RODATA = {
    [ERR_OK] =                     ros_err_ok,
    [ERR_SYNTAX] =                 ros_err_syntax,
    [ERR_STRING_SPACE_EXHUSTED] =  ros_err_string_space,
    [ERR_TOO_MANY_DECLARATIONS] =  ros_err_many_decls,
    [ERR_TOO_MANY_INSTRUCTIONS] =  ros_err_many_instrs,
    [ERR_TOO_MANY_OBJECTS] =       ros_err_many_objects,
    [ERR_MODULE_NOT_DECLARED] =    ros_err_no_module,
    [ERR_TOO_MANY_STATES] =        ros_err_many_states,
    [ERR_STATE_NOT_DECLARED] =     ros_err_no_state,
    [ERR_NOT_A_MODULE] =           ros_err_not_module,
    [ERR_NOT_A_BUFFER] =           ros_err_not_buffer,
    [ERR_END_MISMATCH] =           ros_err_end_mismatch,
    [ERR_OBJECT_NOT_DECLARED] =    ros_err_no_object,
    [ERR_VARIABLE_NOT_DECLARED] =  ros_err_no_variable,
    [ERR_FIELD_NOT_FOUND] =        ros_err_no_field,
    [ERR_FUNCTION_DOES_NOT_EXIST] =  ros_err_no_function,
    [ERR_ALREADY_DEFINED] =        ros_err_defined,
    [ERR_INTERNAL_ERROR] =         ros_err_internal,
    [ERR_FUNCTION_ARGUMENT_TYPE_MISMATCH] =  ros_err_arg_mismatch,
    [ERR_NAME_TOO_LONG] =          ros_err_name_long,
    [ERR_BAD_RULE_RANGE] =         ros_err_rule_range,
    [ERR_NO_SUCH_RULE] =           ros_err_no_rule,
    [ERR_CANNOT_SAVE] =            ros_err_cannot_save,
    [ERR_CANNOT_LOAD] =            ros_err_cannot_load,
    [ERR_NUMBER_RANGE] =           ros_err_num_range,
    [ERR_BAD_IPV4] =               ros_err_bad_ipv4,
    [ERR_OUT_OF_MEMORY] =          ros_err_out_of_memory,
    [ERR_INDEX_RANGE] =            ros_err_index_range,
    [ERR_ASSIGN_TO_LOCAL] =        ros_err_assign_local,
    [ERR_ASSIGN_TO_PARAM] =        ros_err_assign_param,
    [ERR_PARAM_SHAPE] =            ros_err_param_shape,
    [ERR_TOO_MANY_TOKENS] =        ros_err_many_tokens,
    [ERR_TOO_MANY_DEFINES] =       ros_err_many_defines,
    [ERR_NO_DEFINES] =             ros_err_no_defines,
    [ERR_LOCAL_SCOPE] =            ros_err_local_scope,
    [ERR_RESERVED_NAME] =          ros_err_reserved_name,
    [ERR_BLOCK_OPEN] =             ros_err_block_open,
    [ERR_BLOCK_DEPTH] =            ros_err_block_depth,
    [ERR_TOO_MANY_EVENTS] =        ros_err_many_events,
    [ERR_TOO_MANY_PARTS] =         ros_err_many_parts,
    [ERR_MODULE_TOO_LONG] =        ros_err_module_long,
    [ERR_NO_IMPORT] =              ros_err_no_import,
    [ERR_IMPORT_WHERE] =           ros_err_import_where,
    [ERR_IMPORT_MISSING] =         ros_err_import_missing,
    [ERR_LOCAL_IN_UNBOUND] =       ros_err_local_in_unbound,
    [ERR_LOCAL_IN_WHERE] =         ros_err_local_in_where,
    [ERR_SMS_OWNERS] =             ros_err_sms_owners,
    [ERR_ONEWIRE_ROM] =            ros_err_onewire_rom,
    [ERR_EP_PARAM] =               ros_err_ep_param,
    [ERR_HOLE] =                   ros_err_hole,
    [ERR_BAD_CHAR] =               ros_err_bad_char,
    [ERR_INDEX_NOT_CONST] =        ros_err_index_not_const,
    [ERR_EXPR_DEPTH] =             ros_err_expr_depth,
    [ERR_FOR_SHADOW] =             ros_err_for_shadow,
    [ERR_FOR_CONST] =              ros_err_for_const,
    [ERR_SIM_NAME] =               ros_err_sim_name,
    [ERR_SIM_WRITE] =              ros_err_sim_write,
    [ERR_SIM_ONLY] =               ros_err_sim_only,
    [ERR_FAULT_MODE] =             ros_err_fault_mode,
};

// err_tab is a designated-initialiser array, so ANY code without a row in it
// is a NULL -- and csp_print_error walked it with ro_byte, which is a read of
// address zero. `#local` with a long expression hit exactly that:
// ERR_TOO_MANY_TOKENS was in the enum and not in the table, so a line that was
// merely too complex crashed the compiler instead of saying so.
//
// The row is there now, but the guard stays: the next error code added will be
// missing from this table too, and it should print something useless rather
// than segfault while reporting a different mistake.
// ro_ptr, not err_tab[err]. The table is RODATA -- flash on AVR -- and a plain
// subscript reads the DATA space at that address, which is not the table and on
// a part with more flash than RAM is not anything. It came back NULL, so EVERY
// error on an AVR printed the fallback: "internal error", whatever had actually
// gone wrong.
//
// That is the worst possible place for this bug. It does not break a feature --
// it breaks the machine that TELLS you what broke, and it lies with a plausible
// answer rather than an obvious one. A wrong "not declared" would have been read
// as a clue; "internal error" was read as a crash, twice, by two people.
//
// csp_fmt_pindir and csp_fmt_vtype right above have always done it correctly.
NOINLINE static rostring_t csp_format_error(csp_err_t err)
{
    rostring_t f = ((unsigned)err < (sizeof(err_tab)/sizeof(err_tab[0])))
	? (rostring_t)ro_ptr(&err_tab[err]) : NULL;
    return f ? f : ros_err_internal;
}

// Print the current error with its arguments substituted. A light printf:
// %s, %d and %% -- that is every conversion the error texts use.
//
// Needed because embedded has no stdio, and printing the format string raw
// (which is what csp_print_str did) shows the user a literal
// "variable %s is not declared". The format is read with ro_byte so it works
// whether it sits in flash or RAM; the arguments are always plain RAM strings
// (csp_set_err_arg_ix copies ROM names out for exactly this reason).
NOINLINE void csp_print_error(csp_rt_t* st)
{
    rostring_t f = csp_format_error(st->ps.err);
    const uint8_t* fp = (const uint8_t*) f;
    int ai = 0;
    char c;

    while ((c = (char)ro_byte(fp++)) != '\0') {
	if (c != '%') {
	    csp_print_char(c);
	    continue;
	}
	c = (char)ro_byte(fp);
	if (c) fp++;
	switch (c) {
	case 's': {
	    const char* s = (ai < 3) ? (const char*)st->ps.err_args[ai++] : NULL;
	    if (s) csp_print_str(s);
	    break;
	}
	case 'd':
	    csp_print_int((ivalue_t)((ai < 3) ? st->ps.err_args[ai++] : 0));
	    break;
	case 'c':
	    csp_print_char((char)((ai < 3) ? st->ps.err_args[ai++] : '?'));
	    break;
	case '%':
	    csp_print_char('%');
	    break;
	default:                        // unknown conversion: show it verbatim
	    csp_print_char('%');
	    if (c) csp_print_char(c);
	    break;
	}
    }
}

NOINLINE int csp_set_error(csp_rt_t* st, csp_err_t err)
{
    // Don't overwrite a more specific error with generic SYNTAX
    if (st->ps.err == ERR_OK) {
	st->ps.err = err;
	return 1;
    }
    else if ((st->ps.err == ERR_SYNTAX) && (err != ERR_SYNTAX)) {
	st->ps.err = err;
	return 1;
    }
    return 0;
}

void csp_set_err_arg_int(csp_rt_t* st, int i, int ival)
{
    st->ps.err_args[i] = ival;
}

// Token string to the error scratch (grows down from its top), set error with it.
//
// The scratch used to be the top of ram_str, which made this guard compare a
// RAM-local cursor against a LOGICAL string position: with a ROM linked
// (rom_strp = 130 for cpx) it read `err_strp(128) >= 130+...` = false, so no
// argument was ever stored and every "%s" in a message printed blank on the
// board. It has its own buffer now, so the two quantities no longer meet.
NOINLINE void csp_set_err_arg_tstr(csp_rt_t* st, int i, const tstr_t* str)
{
    // CLEARED FIRST. The copy below is conditional -- on space, and on there
    // being a buffer at all (CSP_ERR_STR_BYTES 0 on an exec-only node) -- and
    // leaving the slot alone meant csp_print_error read the PREVIOUS message's
    // pointer for this one's %s.
    st->ps.err_args[i] = 0;
#if CSP_ERR_STR_BYTES > 0
    if (st->ps.err_strp >= (uint32_t)str->len + 1) {
	st->ps.err_strp -= str->len + 1;
	memcpy(&st->err_str[st->ps.err_strp], str->ptr, str->len);
	st->err_str[st->ps.err_strp + str->len] = '\0';
	st->ps.err_args[i] = (uintptr_t)&st->err_str[st->ps.err_strp];
    }
#else
    (void)str;
#endif
}

// Same, for a RODATA string. Copied byte by byte for the same reason
// csp_set_err_arg_ix is: every err_arg has to end up a plain RAM string,
// because neither fprintf nor csp_print_error can tell the segments apart.
NOINLINE void csp_set_err_arg_rostr(csp_rt_t* st, int i, rostring_t str)
{
    st->ps.err_args[i] = 0;              // see csp_set_err_arg_tstr
#if CSP_ERR_STR_BYTES > 0
    {
	int len = ro_strlen(str);

	if (st->ps.err_strp >= (uint32_t)len + 1) {
	    st->ps.err_strp -= len + 1;
	    ro_strcpy(&st->err_str[st->ps.err_strp], str, len + 1);
	    st->ps.err_args[i] = (uintptr_t)&st->err_str[st->ps.err_strp];
	}
    }
#else
    (void)str;
#endif
}

// Decl name. COPIED into the error temp area rather than pointed at in place:
// a ROM-range name lives in FLASH on AVR and a RAM-range one does not, and the
// formatter cannot tell the two apart from the pointer. Copying makes every
// err_arg a plain RAM string, which is what both fprintf and csp_print_error
// expect.
NOINLINE void csp_set_err_arg_ix(csp_rt_t* st, int i, index_t ix)
{
    st->ps.err_args[i] = 0;              // see csp_set_err_arg_tstr
#if CSP_ERR_STR_BYTES > 0
    {
	sindex_t pos = decl_name_pos(st, ix);
	int len = pos ? csp_str_len(st, pos) : 0;

	if (st->ps.err_strp >= (uint32_t)len + 1) {
	    int k;
	    st->ps.err_strp -= len + 1;
	    for (k = 0; k < len; k++)
		st->err_str[st->ps.err_strp + k] = (char)csp_str_char(st, pos, k);
	    st->err_str[st->ps.err_strp + len] = '\0';
	    st->ps.err_args[i] = (uintptr_t)&st->err_str[st->ps.err_strp];
	}
    }
#else
    (void)ix;
#endif
}

NOINLINE void csp_clr_error(csp_rt_t* st)
{
    st->ps.err = ERR_OK;
    st->ps.err_strp = CSP_ERR_STR_BYTES;  // reset temp strings
}

// pointer to a VIEW_SLOT's value_t struct inside its buffer (in the heap)
static inline value_t* csp_slot(csp_rt_t* st, csp_view_t* v, dio_t dir)
{
    // An owner's heap offset is in the view. This used to load st->buf[v->buf]
    // for the two fields it wanted out of sixteen bytes; now there is no buffer
    // to load, and the access is one add. A #constant/#param has ONE copy, in
    // DLOCAL -- see VIEW_F_LOCAL.
    if (csp_view_get_flags(v) & VIEW_F_LOCAL)
	return (value_t*)(st->lheap + csp_view_get_pos(v));
    return (value_t*)(st->heap[dir] + csp_view_get_pos(v));
}

// return pointer to the object/field value slot (VIEW_SLOT only)
NOINLINE value_t* csp_dio_slot(csp_rt_t* st, index_t ix, dio_t dir)
{
    return csp_slot(st, csp_view(st, ix), dir);
}

// return pointer to value pointer for input and output (VIEW_SLOT only)
NOINLINE int csp_dio_slots(csp_rt_t* st, index_t ix, value_t** iptr, value_t** optr)
{
    csp_view_t* v = csp_view(st, ix);
    *iptr = csp_slot(st, v, DIN);
    *optr = csp_slot(st, v, DOUT);
    return 0;
}

// Helper functions for builtin ops
static inline ivalue_t imax(ivalue_t a, ivalue_t b)
{
    return (a > b) ? a : b;
}

static inline ivalue_t imin(ivalue_t a, ivalue_t b)
{
    return (a < b) ? a : b;
}

static inline ivalue_t iabs(ivalue_t a)
{
    return (a < 0) ? -a : a;
}

static inline ivalue_t isign(ivalue_t a)
{
    return (a < 0) ? -1 : (a ? 1 : 0);
}

// `0`, NOT `0.0`. Under USE_FIXPOINT -- which is every AVR, SAMD21 and Due --
// fvalue_t is a Q16.16 INTEGER, and comparing it against a double literal
// promotes it: the whole float library came into the image for this one
// character. __floatsisf and __floatunsisf, 240 bytes, on a part that was
// deliberately built without floating point.
//
// A plain 0 is right in both modes: a float compares against it just as well.
static inline ivalue_t fsign(fvalue_t a)
{
    return (a < 0) ? -1 : (a ? 1 : 0);
}

static inline ivalue_t iclip(ivalue_t x, ivalue_t a, ivalue_t b)
{
    if (x < a) return a;
    if (x > b) return b;
    return x;
}

// v zero-padded to the width nw implies (nw = 100000 -> six digits). Stops at
// nw > 1, not nw > 0: v == 0 satisfies v < nw all the way down to nw == 0, so
// it used to emit six zeros AND then csp_print_uint's "0" -- one digit too many,
// which is why a fixpoint zero printed as 0.0000000 against 1.500000.
int csp_print_uintw(uvalue_t v, ivalue_t nw)
{
    int n = 0;                 // was uninitialised: the leading-zero count was garbage
    while ((nw > 1) && (v < (uvalue_t)nw)) {
	csp_print_char('0');
	nw /= 10;
	n++;
    }
    return n+csp_print_uint(v);
}

#if FVALUE_IS_FIXPOINT
int csp_print_fixpoint(fvalue_t v)
{
    // Print Q16.16 as decimal
    int n;
    int neg = (v < 0);
    uint32_t absv = neg ? -v : v;
    int32_t intpart = absv >> FIX_SHIFT;
    uint32_t fracpart = absv & FIX_MASK;
    // Use 64-bit to avoid overflow: fracpart * 1000000 can exceed 32 bits
    fracpart = (uint32_t)(((uint64_t)fracpart * 1000000) >> FIX_SHIFT);
    if (neg) {
	csp_print_char('-');
	n = 1 + csp_print_uint(intpart);
    }
    else {
	n = csp_print_uint(intpart);
    }
    csp_print_char('.'); n++;
    return n+csp_print_uintw(fracpart, 100000);
}
#endif

NOINLINE int csp_print_value(csp_rt_t* st, vtype_t vt, value_t val)
{
    switch(CSP_MASK(vt, TYPE_BITS)) {
    case V_INTEGER: return csp_print_int(val.i);
    case V_UNSIGNED: return csp_print_uint(val.u);
    case V_FLOAT: return csp_print_float(val.f);
    // Position 0 is "no string": a string variable that was declared without an
    // initialiser holds it. Printing it walked to pos-1 for the length byte and
    // read outside the table -- a segfault on the host, and whatever a board
    // has at that address otherwise. An empty string is the honest rendering.
    case V_STRING:
	if (val.s > 0)
	    csp_print_str_at(st, val.s);
	return 1;
    case V_TIMER: return csp_print_int(val.t.val);
    // csp_print_lit is a statement, so it cannot sit in a return expression
    default: csp_print_lit("???"); return 3;
    }
}

// Built-in function implementations - args are pre-evaluated
// fvalue_t is a signed scalar in both builds -- int32_t for Q16.16, float
// otherwise -- and the fixpoint encoding is monotonic, so a plain comparison
// orders values correctly either way. No op_ wrapper needed for min/max/clip.

// float -> int, toward zero, and to the nearest with halves away from zero.
// Both builds must agree, so the fixpoint side goes through fix_trunc/fix_round
// in csp_fixpoint.h -- the same pair FIX_TO_INT and op_CVTFI now use, so an
// explicit trunc() and an implicit narrowing can no longer disagree.
static ivalue_t fv_trunc(fvalue_t v)
{
#if FVALUE_IS_FIXPOINT
    return (ivalue_t) fix_trunc(v);
#else
    return (ivalue_t)v;                  // a C cast already truncates
#endif
}

static ivalue_t fv_round(fvalue_t v)
{
#if FVALUE_IS_FIXPOINT
    return (ivalue_t) fix_round(v);
#else
    return (v < 0) ? -(ivalue_t)((fvalue_t)0.5 - v) : (ivalue_t)(v + (fvalue_t)0.5);
#endif
}

static value_t fn_min(csp_rt_t* st,uint16_t type,value_t* args,uint8_t nargs)
{
    value_t ret;
    (void)st; (void)nargs;
    if ((type & 0xf) == V_FLOAT)
	ret.f = (args[0].f < args[1].f) ? args[0].f : args[1].f;
    else
	ret.i = imin(args[0].i, args[1].i);
    return ret;
}

static value_t fn_max(csp_rt_t* st,uint16_t type,value_t* args,uint8_t nargs)
{
    value_t ret;
    (void)st; (void)nargs;
    if ((type & 0xf) == V_FLOAT)
	ret.f = (args[0].f > args[1].f) ? args[0].f : args[1].f;
    else
	ret.i = imax(args[0].i, args[1].i);
    return ret;
}

static value_t fn_trunc(csp_rt_t* st,uint16_t type,value_t* args,uint8_t nargs)
{
    value_t ret;
    (void)st; (void)nargs;
    // An integer argument is already whole -- pass it through so generic code
    // does not have to know which it got.
    ret.i = ((type & 0xf) == V_FLOAT) ? fv_trunc(args[0].f) : args[0].i;
    return ret;
}

static value_t fn_round(csp_rt_t* st,uint16_t type,value_t* args,uint8_t nargs)
{
    value_t ret;
    (void)st; (void)nargs;
    ret.i = ((type & 0xf) == V_FLOAT) ? fv_round(args[0].f) : args[0].i;
    return ret;
}

// V_NUMBER argument: no coercion happens on the way in, so the argument still
// carries its own representation and `type` (the call's argcode) says which.
// Dispatch on it the way fn_sign does.
static value_t fn_abs(csp_rt_t* st,uint16_t type,value_t* args,uint8_t nargs)
{
    value_t ret;
    (void)st; (void)nargs;
    if ((type & 0xf) == V_FLOAT) {
	fvalue_t arg = args[0].f;
	ret.f = (arg < 0) ? op_FNEG(arg) : arg;
    }
    else
	ret.i = iabs(args[0].i);
    return ret;
}

static value_t fn_clip(csp_rt_t* st,uint16_t type,value_t* args, uint8_t nargs)
{
    value_t ret;
    (void)st; (void)nargs;
    if ((type & 0xf) == V_FLOAT) {
	fvalue_t x = args[0].f, lo = args[1].f, hi = args[2].f;
	ret.f = (x < lo) ? lo : ((x > hi) ? hi : x);
    }
    else
	ret.i = iclip(args[0].i, args[1].i, args[2].i);
    return ret;
}

static value_t fn_sign(csp_rt_t* st,uint16_t type, value_t* args, uint8_t nargs)
{
    value_t ret;
    (void)st; (void)nargs;
    if ((type&0xf) == V_INTEGER)
	ret.i = isign(args[0].i);
    else
	ret.i = fsign(args[0].f);
    return ret;
}

// Did this timer fire on the cycle now committed?
//
// Not a builtin function any more -- `timeout(T)` compiles to OP_TMO. The body
// lives here rather than in eval_op because the COMPILER needs it too: an
// immediate `> timeout(T)` at the prompt has no instruction stream to run, and
// the alternative was a second copy of these three lines on that side of the
// line.
//
// DIN, not DOUT: `fired` is set by the timer sweep and committed, so a rule
// guarded on it reads the same answer wherever in the cycle it sits.
int csp_timer_fired(csp_rt_t* st, index_t ix)
{
    value_t* vptr = csp_dio_slot(st, ix, DIN);
    return BOOL(value_get_t_fired(vptr));
}

//  FIXME: if not running?
static value_t fn_elapsed(csp_rt_t* st,uint16_t type,
			  value_t* args, uint8_t nargs)
{
    value_t ret;
    index_t ix = args[0].u; // timer
    index_t tx = ix+1;
    value_t* vptr = csp_dio_slot(st, ix, DIN);
    if (value_get_t_running(vptr))
	ret.u = csp_time_ms() - csp_uvalue(st, tx);
    else
	ret.u = value_get_t_period(vptr);
    return ret;
}

//  FIXME: if not running?
static value_t fn_progress(csp_rt_t* st,uint16_t type,
			   value_t* args, uint8_t nargs)
{
    value_t ret;
    index_t ix = args[0].u; // timer
    value_t* vptr = csp_dio_slot(st, ix, DIN);

    if (value_get_t_running(vptr)) {
	index_t tx = ix+1;      // start time
	uint32_t td = csp_time_ms() - csp_uvalue(st, tx);
	uint32_t period = value_get_t_period(vptr);
	ret.f = op_FDIV(op_CVTIF(td), op_CVTIF(period));
    }
    else {
	ret.f = op_CVTIF(1);
    }
    return ret;
}

// FIXME: compile  changed(X) -> OP_CHG
//
// A #variable: its value changed at the last commit (cset), so the new value
// is what the rules read, and the order of the rules does not matter. Taken
// from the dirty set instead, a rule before the writer never saw the change.
// Anything else -- a pin, a frame's field, a #local -- is the dirty set: the
// input sweep marks a pin or a field before the rules, on its way in, as
// rising() has it, and a #local is written and read in the same cycle.
static value_t fn_changed(csp_rt_t* st,uint16_t type,
			  value_t* args, uint8_t nargs)
{
    value_t ret;
    index_t ty = args[0].u;
    int i = st_index(st, ty);
    csp_view_t* v = csp_view(st, ty);
    if ((csp_view_get_kind(v) == VIEW_OWN) &&
	!(csp_view_get_flags(v) & VIEW_F_LOCAL))
	ret.i = BOOL(bitset_tst(st->cset, i));
    else
	ret.i = BOOL(bitset_tst(st->dset, i));
    return ret;
}

// An edge. A PIN: between the two halves of the transaction, DIN what the
// rules read, last cycle's committed value, and DOUT this cycle's sample
// (csp_input writes the shadow; csp_commit copies it over after the rules) --
// the edge on its way in. A VARIABLE: its truth changed at the last commit
// (eset), so the rules read the new value in the cycle the edge is seen.
// DOUT would not do there: any rule may write it, and the last write wins.
static int edge(csp_rt_t* st, index_t ix, int to)
{
    csp_view_t* v = csp_view(st, ix);
    value_t* iptr;
    value_t* optr;
    value_t cv;
    int was, is;

    if (csp_view_get_kind(v) != VIEW_SLOT) {
	if (!bitset_tst(st->eset, st_index(st, ix)))
	    return 0;
	csp_dio_get(st, ix, &cv, DIN);
	return (cv.u != 0) == to;
    }
    csp_dio_slots(st, ix, &iptr, &optr);
    was = (value_get_d_val(iptr) != 0);
    is = (value_get_d_val(optr) != 0);
    return (was != is) && (is == to);
}

static value_t fn_rising(csp_rt_t* st,uint16_t type,
			 value_t* args, uint8_t nargs)
{
    value_t ret;
    ret.i = edge(st, args[0].u, 1);
    return ret;
}

static value_t fn_falling(csp_rt_t* st,uint16_t type,
			  value_t* args, uint8_t nargs)
{
    value_t ret;
    ret.i = edge(st, args[0].u, 0);
    return ret;
}

static value_t fn_print(csp_rt_t* st, uint16_t type,
			 value_t* args,uint8_t nargs)
{
    value_t ret;
    int i;
    ret.i = 0;
    for (i = 0; i < nargs; i++) {
	ret.i += csp_print_value(st, type & 0xf, args[i]);
	type >>= 4;
    }
    return ret;
}

static value_t fn_println(csp_rt_t* st, uint16_t type,
			  value_t* args,uint8_t nargs)
{
    value_t ret;    
    ret = fn_print(st, type, args, nargs);
    ret.i += csp_println();
    csp_flush();
    return ret;
}

static value_t fn_tick(csp_rt_t* st,uint16_t type,value_t* args,uint8_t nargs)
{
    value_t ret;
    (void)st; (void)args; (void)nargs;
    ret.i = csp_time_ms();
    return ret;
}

static value_t fn_cycle(csp_rt_t* st,uint16_t type,value_t* args, uint8_t nargs)
{
    value_t ret;
    (void)args; (void)nargs;
    ret.i = st->cycle;
    return ret;
}

// set latch state and return previous value
static value_t fn_latch(csp_rt_t* st,uint16_t type,value_t* args, uint8_t nargs)
{
    value_t ret;
    (void)args; (void)nargs;
    ret.i = csp_set_latch(st, args[0].i);
    return ret;
}

#ifdef CSP_FAULTS
/* ---------------------------------------------------------------- faults
 *
 * A LAYER BETWEEN THE WORLD AND THE PROGRAM, on a host only. An input with a
 * fault has two values, as in varp: X.true, what the world wrote -- a --sim's
 * rule, a `>' from the panel, a -F row -- and X, what the program reads:
 * X.true through the faults switched on. Without one X is X.true and none of
 * this runs.
 *
 * It sits in the commit: what the world wrote to X this cycle (dirty) is
 * taken as X.true before the values are copied over (csp_fault_pre), and X is
 * put back as the faults make it after (csp_fault_post) -- in both halves, so
 * the program reads it from the next cycle on and the dump shows what the
 * program sees.
 *
 * Switched on by set_fault(X, mode [, n]) in a simulation -- under a guard:
 * a fault on a condition -- or /fault X mode [n] at the console; off by
 * clear_fault(X [, mode]) and /fault X off. The modes are varp's:
 *
 *   stuck0 stuck1 stuck=n    X is 0, 1, n
 *   invert                   !X.true
 *   offset=n                 X.true + n
 *   frozen                   X as it was when the fault came on
 *   delay=n                  X.true n cycles late (1..16), as if it had
 *                            always been what it was when it came on
 *   noise                    anything, again every cycle
 *
 * and in varp's order: delay, invert, offset change X.true in turn; frozen,
 * stuck, stuck1, stuck0, noise replace it, the last of them winning.
 */
#define CSP_MAX_FAULTS   16
#define FAULT_DELAY_MAX  16

typedef struct {
    index_t  ix;                        // the input; BAD_INDEX: a free entry
    uint16_t modes;                     // 1 << mode, every mode on
    ivalue_t truev;                     // X.true
    ivalue_t was;                       // X before the commit
    ivalue_t frozen;
    ivalue_t stuck;
    ivalue_t offset;
    uint8_t  delay;
    ivalue_t ring[FAULT_DELAY_MAX];
} csp_fault_t;

static csp_fault_t fault_tab[CSP_MAX_FAULTS];
static int fault_n;                     // entries in use at most
int csp_fault_dirty;
int csp_fault_gen;

static const char* const fault_names[FAULT_NMODES] = {
    "", "stuck0", "stuck1", "stuck", "invert", "offset", "frozen", "delay", "noise"
};

int csp_fault_mode(const char* s, int len)
{
    int m;
    for (m = 1; m < FAULT_NMODES; m++)
	if (((int)strlen(fault_names[m]) == len) && (memcmp(fault_names[m], s, len) == 0))
	    return m;
    return FAULT_NONE;
}

const char* csp_fault_name(int mode)
{
    return ((mode > 0) && (mode < FAULT_NMODES)) ? fault_names[mode] : "";
}

static ivalue_t fault_get(csp_rt_t* st, index_t ix, dio_t dir)
{
    value_t v;
    csp_dio_get(st, ix, &v, dir);
    return v.i;
}

static void fault_put(csp_rt_t* st, index_t ix, ivalue_t x)
{
    value_t v;
    v.i = x;
    csp_dio_set(st, ix, v, DIN);
    csp_dio_set(st, ix, v, DOUT);
}

static csp_fault_t* fault_of(index_t ix)
{
    int i;
    for (i = 0; i < fault_n; i++)
	if (fault_tab[i].ix == ix)
	    return &fault_tab[i];
    return NULL;
}

// A program's input, a #digital or #analog it reads: what a fault breaks.
static int fault_input(csp_rt_t* st, index_t ix)
{
    int t = decl(st, INDEX(ix), type);
    return ((t == DECL_DIGITAL) || (t == DECL_ANALOG)) &&
	(decl(st, INDEX(ix), dir) & DIR_IN);
}

int csp_fault_set(csp_rt_t* st, index_t ix0, int mode, ivalue_t arg)
{
    index_t ix = MAKE_INDEX(GLOBAL, INDEX(ix0));
    csp_fault_t* f;
    uint16_t bit;
    int i;

    if ((mode <= FAULT_NONE) || (mode >= FAULT_NMODES) || !fault_input(st, ix))
	return -1;
    bit = (uint16_t)(1u << mode);
    if ((f = fault_of(ix)) == NULL) {
	for (i = 0; (i < fault_n) && (fault_tab[i].ix != BAD_INDEX); i++)
	    ;
	if (i == CSP_MAX_FAULTS)
	    return -1;
	if (i == fault_n)
	    fault_n++;
	f = &fault_tab[i];
	memset(f, 0, sizeof(*f));
	f->ix = ix;
	f->truev = fault_get(st, ix, DIN);  // no fault yet: X is X.true
    }
    switch (mode) {
    case FAULT_STUCK:  f->stuck = arg; break;
    case FAULT_OFFSET: f->offset = arg; break;
    case FAULT_FROZEN:
	if (!(f->modes & bit))
	    f->frozen = fault_get(st, ix, DIN);
	break;
    case FAULT_DELAY: {
	int n = (arg < 1) ? 1 : (arg > FAULT_DELAY_MAX) ? FAULT_DELAY_MAX : (int)arg;
	if (!(f->modes & bit) || (f->delay != n)) {
	    f->delay = (uint8_t)n;
	    for (i = 0; i < n; i++)
		f->ring[i] = f->truev;
	}
	break;
    }
    default: break;
    }
    if (!(f->modes & bit))
	csp_fault_gen++;
    f->modes |= bit;
    return 0;
}

// mode FAULT_NONE: every fault of X. The world's value comes back at the
// next commit.
int csp_fault_clear(csp_rt_t* st, index_t ix0, int mode)
{
    csp_fault_t* f = fault_of(MAKE_INDEX(GLOBAL, INDEX(ix0)));
    uint16_t bits = (mode == FAULT_NONE) ? 0xffffu : (uint16_t)(1u << mode);
    (void)st;
    if (f == NULL)
	return 0;
    if (f->modes & bits)
	csp_fault_gen++;
    f->modes &= (uint16_t)~bits;
    return 0;
}

// The i:th entry in use, for /fault and the dump: 0 past the last.
int csp_fault_at(int i, index_t* ix, uint16_t* modes, ivalue_t* truev)
{
    int k, n = 0;
    for (k = 0; k < fault_n; k++) {
	if ((fault_tab[k].ix == BAD_INDEX) || (fault_tab[k].modes == 0))
	    continue;
	if (n++ == i) {
	    *ix = fault_tab[k].ix;
	    *modes = fault_tab[k].modes;
	    *truev = fault_tab[k].truev;
	    return 1;
	}
    }
    return 0;
}

// A mode as it is written, with its number: "stuck=5", "delay=3", "invert".
int csp_fault_word(index_t ix, int mode, char* buf, int size)
{
    csp_fault_t* f = fault_of(ix);
    long n;
    switch (mode) {
    case FAULT_STUCK:  n = f ? (long)f->stuck : 0; break;
    case FAULT_OFFSET: n = f ? (long)f->offset : 0; break;
    case FAULT_DELAY:  n = f ? (long)f->delay : 0; break;
    default:
	return snprintf(buf, size, "%s", csp_fault_name(mode));
    }
    return snprintf(buf, size, "%s=%ld", csp_fault_name(mode), n);
}

// Before the commit: what the world wrote this cycle is X.true.
void csp_fault_pre(csp_rt_t* st)
{
    int i;
    for (i = 0; i < fault_n; i++) {
	csp_fault_t* f = &fault_tab[i];
	if (f->ix == BAD_INDEX)
	    continue;
	f->was = fault_get(st, f->ix, DIN);
	if (bitset_tst(st->dset, st_index(st, f->ix)))
	    f->truev = fault_get(st, f->ix, DOUT);
    }
}

#define FON(f, m) ((f)->modes & (1u << (m)))

// After it: X as the faults make it; a fault gone, the world's.
void csp_fault_post(csp_rt_t* st)
{
    int i;
    for (i = 0; i < fault_n; i++) {
	csp_fault_t* f = &fault_tab[i];
	ivalue_t v;
	int dig;

	if (f->ix == BAD_INDEX)
	    continue;
	if (f->modes == 0) {
	    if (f->was != f->truev)
		csp_fault_dirty = 1;
	    fault_put(st, f->ix, f->truev);
	    f->ix = BAD_INDEX;
	    continue;
	}
	dig = (decl(st, INDEX(f->ix), type) == DECL_DIGITAL);
	v = f->truev;
	if (FON(f, FAULT_DELAY)) {
	    int n = f->delay;
	    v = f->ring[n - 1];
	    memmove(&f->ring[1], &f->ring[0], (size_t)(n - 1) * sizeof(ivalue_t));
	    f->ring[0] = f->truev;
	}
	if (FON(f, FAULT_INVERT))
	    v = dig ? !v : v;
	if (FON(f, FAULT_OFFSET))
	    v = v + f->offset;
	if (FON(f, FAULT_FROZEN)) v = f->frozen;
	if (FON(f, FAULT_STUCK))  v = f->stuck;
	if (FON(f, FAULT_STUCK1)) v = 1;
	if (FON(f, FAULT_STUCK0)) v = 0;
	if (FON(f, FAULT_NOISE))  v = dig ? (rand() & 1) : (rand() & 0x3ff);
	if (dig)
	    v = BOOL(v);
	else if (v < 0)
	    v = 0;
	if (f->was != v)
	    csp_fault_dirty = 1;
	fault_put(st, f->ix, v);
    }
    while ((fault_n > 0) && (fault_tab[fault_n - 1].ix == BAD_INDEX))
	fault_n--;
}

static value_t fn_set_fault(csp_rt_t* st, uint16_t type, value_t* args, uint8_t nargs)
{
    value_t ret;
    (void)type;
    ret.i = (csp_fault_set(st, args[0].u, (int)args[1].i,
			   (nargs > 2) ? args[2].i : 0) == 0);
    return ret;
}

static value_t fn_clear_fault(csp_rt_t* st, uint16_t type, value_t* args, uint8_t nargs)
{
    value_t ret;
    (void)type;
    ret.i = (csp_fault_clear(st, args[0].u, (nargs > 1) ? (int)args[1].i : FAULT_NONE) == 0);
    return ret;
}
#endif /* CSP_FAULTS */


#define CSP_FUNC_ENT(str, a, p, rt, args, f)	\
    {.name=(str),.namelen=sizeof((str))-1,.arity=(a),			\
	    .flags=((p)?FUNC_PURE:0)|FUNC_RONAME,			\
	    .rtype=(rt),.argtypes=(args),.fn=(f)}

// Built-in function table
// { name, namelen, nargs, rtype, argtypes, fn }
const csp_func_t csp_builtin_funcs[] RODATA = {
    // match functions
    // V_NUMBER in and out -- see fn_abs. A float anywhere makes the whole call
    // float, and process_fcall promotes the other arguments to match so the
    // callee never compares an integer against a fixpoint word.
    CSP_FUNC_ENT(s_min,     2, 1, V_NUMBER,  MAKE_TYPE2(V_NUMBER,V_NUMBER), fn_min ),
    CSP_FUNC_ENT(s_max,     2, 1, V_NUMBER,  MAKE_TYPE2(V_NUMBER,V_NUMBER), fn_max ),
    // V_NUMBER in and V_NUMBER out: abs(int) is an int, abs(float) a float.
    // One entry, no overload -- the function-index field is 5 bits and the
    // call instruction is exactly 32, so entries are not cheap.
    CSP_FUNC_ENT(s_abs,     1, 1, V_NUMBER,  MAKE_TYPE1(V_NUMBER),  fn_abs ),
    CSP_FUNC_ENT(s_sign,    1, 1, V_INTEGER, MAKE_TYPE1(V_NUMBER),  fn_sign ),
    CSP_FUNC_ENT(s_clip,    3, 1, V_NUMBER,  MAKE_TYPE3(V_NUMBER,V_NUMBER,V_NUMBER), fn_clip),
    // Explicit narrowing. Needed once an implicit float->int in an argument
    // position stops being silently accepted -- and they differ: trunc goes
    // toward zero, round to the nearest with halves away from zero.
    CSP_FUNC_ENT(s_trunc,   1, 1, V_INTEGER, MAKE_TYPE1(V_NUMBER),  fn_trunc),
    CSP_FUNC_ENT(s_round,   1, 1, V_INTEGER, MAKE_TYPE1(V_NUMBER),  fn_round),
    // timer functions
    // (timeout is OP_TMO, not a call -- see csp_timer_fired)
    CSP_FUNC_ENT(s_elapsed,  1, 0, V_INTEGER, MAKE_TYPE1(V_TIMER), fn_elapsed),
    CSP_FUNC_ENT(s_progress, 1, 0, V_FLOAT, MAKE_TYPE1(V_TIMER), fn_progress),
    // variable changed detection
    CSP_FUNC_ENT(s_changed, 1, 0, V_INTEGER, MAKE_TYPE1(V_INDEX), fn_changed),
    CSP_FUNC_ENT(s_rising,  1, 0, V_INTEGER, MAKE_TYPE1(V_EDGE), fn_rising),
    CSP_FUNC_ENT(s_falling, 1, 0, V_INTEGER, MAKE_TYPE1(V_EDGE), fn_falling),

    // print 1..4 arguments
    CSP_FUNC_ENT(s_print,   1, 0, V_INTEGER, MAKE_TYPE1(V_ANY),  fn_print),
    CSP_FUNC_ENT(s_print,   2, 0, V_INTEGER, MAKE_TYPE2(V_ANY,V_ANY),  fn_print),
    CSP_FUNC_ENT(s_print,   3, 0, V_INTEGER, MAKE_TYPE3(V_ANY,V_ANY,V_ANY),  fn_print),
    CSP_FUNC_ENT(s_print,   4, 0, V_INTEGER, MAKE_TYPE4(V_ANY,V_ANY,V_ANY,V_ANY),  fn_print),
    // println 0..4 arguments    
    CSP_FUNC_ENT(s_println, 0, 0, V_INTEGER, MAKE_TYPE0(),       fn_println),
    CSP_FUNC_ENT(s_println, 1, 0, V_INTEGER, MAKE_TYPE1(V_ANY),  fn_println),
    CSP_FUNC_ENT(s_println, 2, 0, V_INTEGER, MAKE_TYPE2(V_ANY,V_ANY),  fn_println),
    CSP_FUNC_ENT(s_println, 3, 0, V_INTEGER, MAKE_TYPE3(V_ANY,V_ANY,V_ANY),  fn_println),
    CSP_FUNC_ENT(s_println, 4, 0, V_INTEGER, MAKE_TYPE4(V_ANY,V_ANY,V_ANY,V_ANY),  fn_println),
    CSP_FUNC_ENT(s_tick,    0, 0, V_INTEGER, MAKE_TYPE0(),       fn_tick),
    CSP_FUNC_ENT(s_cycle,   0, 0, V_INTEGER, MAKE_TYPE0(),       fn_cycle),
    CSP_FUNC_ENT(s_latch,   1, 0, V_INTEGER, MAKE_TYPE1(V_INTEGER), fn_latch),
#ifdef CSP_FAULTS
    // a --sim's only (csp_compile.c fault_words): after every other, so a
    // board's table, which has none of them, numbers the rest the same
    CSP_FUNC_ENT(s_set_fault,   2, 0, V_INTEGER, MAKE_TYPE2(V_INDEX,V_INTEGER), fn_set_fault),
    CSP_FUNC_ENT(s_set_fault,   3, 0, V_INTEGER, MAKE_TYPE3(V_INDEX,V_INTEGER,V_INTEGER), fn_set_fault),
    CSP_FUNC_ENT(s_clear_fault, 1, 0, V_INTEGER, MAKE_TYPE1(V_INDEX), fn_clear_fault),
    CSP_FUNC_ENT(s_clear_fault, 2, 0, V_INTEGER, MAKE_TYPE2(V_INDEX,V_INTEGER), fn_clear_fault),
#endif
};

// RODATA like the table it counts. It is a compile-time constant that spent its
// life in RAM on every target because the attribute was missing -- one byte, but
// the principle is the whole point: a const in core code belongs in flash, and
// the two readers below go through ro_byte to get it.
//
// Found by `make ro_poison`. NOT by `make ro_check`, which looks for `name[` and
// therefore cannot see a scalar -- see the note in doc/RO_POISON.md.
const uint8_t csp_num_builtin_funcs RODATA =
    sizeof(csp_builtin_funcs)/sizeof(csp_builtin_funcs[0]);

// Declaration index of object number `m`.
//
// object[] is a cache that csp_rt_start rebuilds, and it lives with the other
// derived tables in the middle of the arena -- so between a `#Module inst` line
// and the next rebuild it does not cover the new object at all. That window is
// real: /pause defers the rebuild, and /list reads object names through here.
//
// The durable record is in the declaration itself (mq.m), so fall back to a scan
// when the cache cannot answer. The scan is O(nd) and only listing ever takes
// it; everything on a cycle runs after a rebuild and hits the table.

// enq all rules that depend on declaration x
NOINLINE void csp_enq_elist(csp_rt_t* st, index_t x)
{
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    int i;
    index_t ix = INDEX(x);
    uint8_t obj = OBJ(x);
    // A CURRENT-relative write (a module rule touching its own object's field)
    // must enqueue under the concrete object, not the CURRENT placeholder, or
    // the dispatcher can't restore the right instance context.
    if (obj == CURRENT)
	obj = st->cur;
    // baked ROM graph in flash: ROM decl -> ROM rules that read it
    if (st->rom_nedg && (ix < st->rom_nd)) {
	index_t base = ro_word(&st->rom_p.ofs[ix]);
	index_t n    = ro_word(&st->rom_p.idg[ix]);
	for (i = 0; i < (int)n; i++)
	    csp_enq(st, obj, ro_word(&st->rom_p.edg[base+i]));
    }
    // runtime RAM graph: any decl -> RAM rules that read it. Only decls the graph
    // was built for have edges; one added since (ix >= graph_n) has none yet.
    if (ix < st->es.graph_n) {
	index_t base = st->es.ofs[ix];
	for (i = 0; i < st->es.idg[ix]; i++)
	    csp_enq(st, obj, st->es.edg[base+i]);  // rule instruction index
    }
#endif
}

// --- buffer heap access (VIEW_HEAP) ----------------------------------------
// Dormant in step 2 (no HEAP views are emitted yet); exercised from step 3.

// Where a HEAP or OWN view's bits live: the base pointer, the start bit inside
// it, and how many bytes a whole-storage access covers.
//
// The two kinds differ only here. A VIEW_HEAP reads its base and size from the
// buffer it looks into; an owner has neither, so the base comes from its own
// heap offset, the start bit is zero (it owns the whole thing) and the size
// follows from the width the declaration gave.
NOINLINE static uint8_t* heap_base(csp_rt_t* st, csp_view_t* vw, dio_t dir,
				   uint16_t* bitp, uint8_t* nbytesp)
{
    if (csp_view_get_kind(vw) == VIEW_HEAP) {
	csp_buf_t* b = &st->buf[csp_view_get_buf(vw)];
	// es.bshift is a runtime subscript's byte (OP_SETOX, bits mode), and
	// is non-zero only for the one access that follows it.
	*bitp = csp_view_get_pos(vw) + st->es.bshift;
	*nbytesp = (uint8_t)csp_buf_get_nbytes(b);
	return st->heap[dir] + csp_buf_get_hp(b);
    }
    *bitp = 0;
    // (len+1 bits) rounded up
    *nbytesp = (uint8_t)((csp_view_get_len(vw)+8)>>3); 
    // A #local has ONE copy, in the DLOCAL region, whatever the direction: a
    // rule after the one that wrote it reads it in the same cycle. The commit
    // never copies it -- heap_dset_copy skips it -- since the DOUT address its
    // pos would give lies past the block.
    if (csp_view_get_flags(vw) & VIEW_F_LOCAL)
	return st->lheap + csp_view_get_pos(vw);
    return st->heap[dir] + csp_view_get_pos(vw);
}

NOINLINE static value_t csp_heap_get(csp_rt_t* st, csp_view_t* vw, dio_t dir)
{
    uint16_t bit;
    uint8_t nbytes;
    uint8_t* p = heap_base(st, vw, dir, &bit, &nbytes);
    value_t v;
    v.u = 0;
    if (csp_view_get_flags(vw) & VIEW_F_SIMPLE) { // whole storage, byte aligned
	uint8_t n = nbytes;
	if (n > sizeof(value_t)) n = sizeof(value_t);
	memcpy(&v, p, n);
    }
    else
	csp_bits_get(p, &v.u, bit, csp_view_get_len(vw) + 1,
		     csp_view_get_endian(vw) == E_BIG);
    // Sign-extend a signed value from its own width up to the container, so a
    // negative CAN signal -- or a #variable X:8 = -16 -- reads back negative.
    // Both paths zero-extend, the byte-aligned one too; unsigned values keep
    // that, as do 32-bit-wide ones (no spare high bits to fill).
    if (csp_view_get_vt(vw) == V_INTEGER) {
	uint8_t nbits = csp_view_get_len(vw) + 1;
	if ((nbits < 32) && (v.u & ((uvalue_t)1 << (nbits - 1))))
	    v.u |= ~(((uvalue_t)1 << nbits) - 1);
    }
    return v;
}

NOINLINE static void csp_heap_set(csp_rt_t* st, csp_view_t* vw, dio_t dir,
				  value_t v)
{
    uint16_t bit;
    uint8_t nbytes;
    uint8_t* p = heap_base(st, vw, dir, &bit, &nbytes);
    if (csp_view_get_flags(vw) & VIEW_F_SIMPLE) {       // whole storage, byte aligned
	uint8_t n = nbytes;
	if (n > sizeof(value_t)) n = sizeof(value_t);
	memcpy(p, &v, n);
    }
    else
	csp_bits_set(p, v.u, bit, csp_view_get_len(vw) + 1,
		     csp_view_get_endian(vw) == E_BIG);
}

// A digital/analog/timer decl carries vt=V_INTEGER (its value type); the
// union member for its config lives under the decl *type*. Map type -> the
// vtype the pin/port/dir/... helpers switch on. Plain vars keep their vt.
// decl_cfg_vt and leaf_cfg_vt are WORDS now (utils/words.terms), and they
// are three deep: dtype and dvt find the declaration's two fields, cfg_vt
// decides the layout from them.

// The type a leaf's value SLOT is laid out with. Four callers used to write
// decl_cfg_vt(decl(st,i,type), decl(st,i,vt)) -- two csp_get_decl calls, each
// spilling the whole decl to the stack (see setup_buffer). One read serves both
// fields.

NOINLINE void csp_string_set_part(csp_rt_t* st, value_t* vslot,
				  csp_part_t part, value_t v)
{
    if (part == PART_VAL)
	vslot->s = v.s;
}

NOINLINE void csp_view_set_part(csp_rt_t* st, csp_view_t* vw,
				value_t v, csp_part_t part, dio_t dir)
{
    if (part == PART_VAL)
	csp_heap_set(st, vw, dir, v);
    // Endian lives in the view, so it works for either kind.
    else if (part == PART_ENDIAN) {
	if ((v.i >= E_NATIVE) && (v.i <= E_BIG))
	    csp_view_set_endian(vw, v.i);
    }
    // Everything below reads st->buf[vw->buf], and an OWNER has no buffer --
    // `buf` is not a valid index for one. A #variable has no transport state to
    // set anyway, so this is the right answer as well as the safe one.
    else if (csp_view_get_kind(vw) != VIEW_HEAP)
	return;
    // A frame's transport state lives on the BUFFER, not in a value slot,
    // and is a command rather than a value -- so it is not DIN/DOUT
    // shadowed and does not go through the dirty set.
    else if (part == PART_DIR) {
	csp_buf_set_dir(&st->buf[csp_view_get_buf(vw)], v.i);
    }
	    
    // Every transport that moves bytes, not TR_CAN alone. `.tx`, `.rx` and
    // `.dlc` describe a transfer, and a transfer is what a transport IS -- the
    // test was written when CAN was the only one.
    else if (csp_buf_get_transport(&st->buf[csp_view_get_buf(vw)]) != TR_NONE) {
	csp_buf_t* bp = &st->buf[csp_view_get_buf(vw)];
	if (part == PART_TX) {
	    if (v.i)
		csp_buf_or_flags(st, csp_view_get_buf(vw), BUF_F_TX);
	    else
		csp_buf_and_flags(st, csp_view_get_buf(vw), ~BUF_F_TX);
	}
	else if (part == PART_DLC) {
	    // Clamped, not rejected: the heap holds nbytes and no more, so
	    // a longer frame would read past the buffer.
	    ivalue_t n = v.i;
	    ivalue_t nb;
	    if (n < 0) n = 0;
	    nb=csp_buf_get_nbytes(bp);
	    if (n > nb)
		n = nb;
	    csp_buf_set_dlc(bp, (uint8_t)n);
	}
	// A CAN frame's id is its xref, and reception compares against xref
	// frame by frame, so `F.id = CanId` in INIT is all it takes to move a
	// buffer to another id -- the id can be a #param. CAN only: for every
	// other transport xref packs something else (a pin, an address, the
	// SMS owners), and writing a number over it would break the link.
	// This used to fall through for CAN too, so the write compiled and did
	// nothing.
	else if ((part == PART_ID) &&
		 (csp_buf_get_transport(bp) == TR_CAN)) {
	    csp_buf_set_xref(bp, v.u);
	}
    }
}

// Set value part in dio (config data & value)
NOINLINE void csp_dio_set_part(csp_rt_t* st, index_t ix, value_t v,
			       csp_part_t part, dio_t dir)
{
    csp_view_t* vw = csp_view(st, ix);
    // Anything that is not a plain value_t slot carries only a VALUE -- a
    // bit-field has no pin, port or period. VIEW_OWN joins VIEW_HEAP here: it is
    // the same bit-field access, just over storage it owns rather than borrows.
    if (csp_view_get_kind(vw) != VIEW_SLOT) {
	csp_view_set_part(st, vw, v, part, dir);
	return;
    }
    else {
	value_t* vslot = csp_slot(st, vw, dir);
	vtype_t cvt = (vtype_t)csp_leaf_cfg_vt(st, ix);  // read the decl only on this path
	// A string slot holds a whole position, not bitfields -- it is the one
	// value type csp_part.h does not describe. Everything else is a row in
	// the layout table (and a type with no rows writes nothing).
	if (cvt == V_STRING)
	    csp_string_set_part(st, vslot, part, v);
	else
	    csp_part_set(vslot, cvt, part, v);
    }
}

NOINLINE void csp_dio_set_val_part(csp_rt_t* st, value_t* vslot,
				   vtype_t vt, value_t v)
{
    switch(CSP_MASK(vt, TYPE_BITS)) {
    case V_TIMER:                       // a write is a request: see csp_output_timer
	value_set_t_val(vslot, v.i);
	value_set_t_req(vslot, 1);
	break;
    case V_DIGITAL: value_set_d_val(vslot, v.i); break;
    case V_ANALOG:  value_set_a_val(vslot, v.i); break;
	//case V_STRING:  vslot->s = v.i; break;
    case V_STRING:  value_set_s_val(vslot, v.s); break;		
    default: *vslot = v; break;
    }
}

// The VALUE-SLOT string (a #constant): the position is the whole slot, so read
// it as one -- like csp_string_set_part and every other slot helper here.
// It must NOT go through csp_heap_get: setup_slot fills in kind/vt/buf and
// leaves pos/len/endian zero, so the bit path would read len+1 == ONE bit of
// the position and answer 0 or 1. A string VARIABLE is a heap view with a real
// pos/len and answers from csp_view_get_part instead.
NOINLINE void csp_string_get_part(csp_rt_t* st, value_t* vslot, value_t* vp,
				  csp_part_t part)
{
    sindex_t s = vslot->s;
    if (part == PART_VAL)
	vp->i = s;
    else if (part == PART_LEN)
	vp->i = (s == 0) ? 0 : csp_str_len(st, s);
}

NOINLINE void csp_dio_get_val_part(csp_rt_t* st, value_t* vslot,
				   vtype_t vt, value_t* vp)
{
    switch(CSP_MASK(vt, TYPE_BITS)) {
    case V_TIMER:   vp->i = value_get_t_val(vslot); break;
    case V_DIGITAL: vp->i = value_get_d_val(vslot); break;
	// a.val is unsigned:16 and cannot hold a negative, so a signed analog
	// stores the low 16 bits and gets them sign-extended back here. That
	// round-trips: csp_dio_set_val_part truncates the same 16 bits.
    case V_ANALOG: {
	uint16_t v = value_get_a_val(vslot);
	vp->i = (vt & CFG_SIGNED) ? (ivalue_t)((int16_t)v) : (ivalue_t)v;
	break;
    }
    case V_STRING:  vp->i = value_get_s_val(vslot); break;
    default: *vp = *vslot; break;
    }
}

NOINLINE void csp_view_get_part(csp_rt_t* st, csp_view_t* vw, value_t* vp,
				csp_part_t part, dio_t dir)
{
    // An OWNER has no buffer, so `bp` must not be dereferenced for one. Only
    // PART_VAL, PART_ENDIAN and PART_LEN answer from the view itself; every
    // other case here is buffer state, and reads 0 for a leaf that has none --
    // which is the truth: a #variable has no transport, no frame id, no dlc.
    csp_buf_t* bp = (csp_view_get_kind(vw) == VIEW_HEAP) ?
	&st->buf[csp_view_get_buf(vw)] : NULL;
    vp->u = 0;
    switch (CSP_MASK(part, PART_BITS)) {
    case PART_VAL: *vp = csp_heap_get(st, vw, dir); break;
	// Direction is a property of the buffer, so it answers for a plain
	// #buffer as well as a CAN frame -- and for a #field,  which reads
	// its frame's direction.
    case PART_DIR: if (bp) vp->i = csp_buf_get_dir(bp); break;
	// Endianness is a property of the VIEW (a bound field / #field decides
	// how its bits are laid out), so it answers from there and not from a
	// value slot -- a heap view has none.
    case PART_ENDIAN: vp->i = csp_view_get_endian(vw); break;
	// Frame state, read off the buffer. A #field answers for its frame
	// too: `A.rx` and `F201.rx` are the same fact.
    case PART_RX:
	if (bp && (csp_buf_get_transport(bp) != TR_NONE))
	    vp->i = BOOL(csp_buf_get_flags(bp) & BUF_F_RX);
	break;
    case PART_TX:
	if (bp && (csp_buf_get_transport(bp) != TR_NONE))
	    vp->i = BOOL(csp_buf_get_flags(bp) & BUF_F_TX);
	break;
    case PART_ID:
	if (bp && (csp_buf_get_transport(bp) != TR_NONE))
	    vp->i = (ivalue_t)csp_buf_get_xref(bp);
	break;
    case PART_DLC:
	if (bp && (csp_buf_get_transport(bp) != TR_NONE))
	    vp->i = csp_buf_get_dlc(bp);
	break;
	// A plain #variable gets an auto-buffer (setup_variable -> setup_buffer),
	// so a string variable is a HEAP view and lands HERE, not in the value-slot
	// switch below -- which is for the config+value leaves (digital, analog,
	// timer, constant). A string CONSTANT does take that path, so both need it.
    case PART_LEN: {
	value_t sv = csp_heap_get(st, vw, dir);
	if ((csp_view_get_vt(vw) == V_STRING) && (sv.s > 0))
	    vp->i = csp_str_len(st, sv.s);
	break;	
    }
    default: break;
    }
}

NOINLINE void csp_dio_get_part(csp_rt_t* st, index_t ix, value_t* vp,
			       csp_part_t part, dio_t dir)
{
    csp_view_t* vw = csp_view(st, ix);
    // bit-fields only carry a value, no pin/port
    if (csp_view_get_kind(vw) != VIEW_SLOT) {
	vp->u = 0;
	csp_view_get_part(st, vw, vp, part, dir);
    }
    else {
	value_t* vslot = csp_slot(st, vw, dir);
	vtype_t cvt = (vtype_t)csp_leaf_cfg_vt(st, ix);  // read the decl only on this path
	if (cvt == V_STRING)                // see csp_dio_set_part
	    csp_string_get_part(st, vslot, vp, part);
	else
	    csp_part_get(vslot, cvt, part, vp);
    }
}

NOINLINE void csp_dio_set(csp_rt_t* st, index_t ix, value_t v, dio_t dir)
{
    csp_view_t* vw = csp_view(st, ix);
    if (csp_view_get_kind(vw) != VIEW_SLOT) {
	csp_heap_set(st, vw, dir, v);
	return;
    }
    csp_dio_set_val_part(st, csp_slot(st, vw, dir), (vtype_t)csp_leaf_cfg_vt(st, ix), v);
}

NOINLINE void csp_dio_get(csp_rt_t* st, index_t ix, value_t* vp, dio_t dir)
{
    csp_view_t* vw = csp_view(st, ix);
    if (csp_view_get_kind(vw) != VIEW_SLOT) {
	*vp = csp_heap_get(st, vw, dir);
	return;
    }
    csp_dio_get_val_part(st, csp_slot(st, vw, dir), (vtype_t)csp_leaf_cfg_vt(st, ix), vp);
}

// A #local is READABLE IN THE CYCLE IT IS WRITTEN -- that is the whole reason it
// exists, and it is what lets a chain of them settle in one cycle instead of one
// cycle per step. Every other leaf follows the transaction rule: a rule reads
// what was committed at the end of the previous cycle.
//
// So a #local has one copy, in the DLOCAL region, and both directions go to it
// (heap_base). It is still marked dirty -- changed() reads the dirty set -- but
// the commit skips it. It used to be a pair like any variable, with the write
// mirrored into DIN here: twice the bytes for the same value.

// A timer is written EVEN WITH THE SAME VALUE: `T = 1' on a running timer
// starts it over, and the write is what says so (csp_output_timer). Only a
// slot can be a timer, so a plain variable pays one view read for the test.
NOINLINE static int is_timer_leaf(csp_rt_t* st, index_t n)
{
    return (csp_view_get_kind(csp_view(st, n)) == VIEW_SLOT) &&
	(csp_leaf_cfg_vt(st, n) == V_TIMER);
}

NOINLINE void csp_set_value(csp_rt_t* st, index_t n, value_t v)
{
    value_t cv;
    int tm;

    csp_dio_get(st, n, &cv, DOUT);
    tm = is_timer_leaf(st, n);
    if ((v.u != cv.u) || tm) {
	int i = st_index(st, n);
	value_t nv;
	// Compared AS STORED: a :1 pin keeps 1 of the -1 a comparison gives,
	// a :8 the low byte. Compared as written, `Dout = X != 0` was a change
	// every cycle and the loop never settled.
	csp_dio_set(st, n, v, DOUT);    // a #local: its one copy, see heap_base
	csp_dio_get(st, n, &nv, DOUT);
	if ((nv.u == cv.u) && !tm)
	    return;
	bitset_set(st->dset, i);
	// A #local in the shared frame is not a change: every instance's
	// formula "changes" the slot the one before it left, and counted, the
	// loop never settled and a board never slept. What it is this cycle is
	// all anyone can read. A local with a slot of its own -- an out, one
	// watched by changed() -- counts like a variable, as in the C, where
	// those live in the state and the frame's do not.
	{
	    csp_view_t* vw = csp_view(st, n);
	    if (!(csp_view_get_flags(vw) & VIEW_F_LOCAL) ||
		(csp_view_get_pos(vw) >= st->lframe))
		st->es.anyd = CSP_TRUE;
	}
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
	if (st->reactive)
	    csp_enq_elist(st,n);
#endif
	st->es.update++;
    }
}

// A DECL_VARIABLE named "State" holds a state NUMBER; show it symbolically, the
// way /list does, so "ON" does not read as "3". Same rule as the disassembler's
// is_state_var: only that name, so a plain "T=1" is never mistaken for a state.
// ONE of these. csp_print.c carried a second copy, spelled the same way except
// that it bounded the index and this one did not -- so the runtime read past
// the declaration table where the listing refused to. The bound comes from
// dtype now, which is where every question about a declaration starts.
//
// Takes a full index: the selector bit is what decl_name_pos needs, and
// dtype masks it off for the table lookup.
NOINLINE int state_is_state_var(csp_rt_t* st, index_t ix)
{
    if (csp_dtype(st, ix) != DECL_VARIABLE)
	return 0;
    return csp_str_eq_ro(st, decl_name_pos(st, ix), ros_State, 5);
}

NOINLINE value_t csp_value(csp_rt_t* st, index_t n)
{
    value_t cv;
    csp_dio_get(st, n, &cv, DIN);
    return cv;
}

NOINLINE void csp_set_ivalue(csp_rt_t* st, index_t n, ivalue_t v)
{
    value_t vv;
    vv.i = v;
    csp_set_value(st, n, vv);
}

NOINLINE void csp_set_fvalue(csp_rt_t* st, index_t n, fvalue_t v)
{
    value_t vv;
    vv.f = v;
    csp_set_value(st, n, vv);
}

NOINLINE csp_func_fn func_fn(const csp_func_t* fn, int i, int rom)
{
    return (csp_func_fn) rdvp(&fn[i].fn, rom);
}

NOINLINE uint8_t func_arity(const csp_func_t* fn, int i, int rom)
{
    return rd8(&fn[i].arity, rom);
}

// Maybe used for special opcode without registers
NOINLINE value_t eval0(opcode_t op)
{
    value_t x;    
    switch(CSP_MASK(op, CSP_OPCODE_BITS)) {
    default: x.i = 0; break;
    }
    return x;
}

// opcodes that do not return x register, return
// return 0: stop
// return 1: continue with next istruction
// return n: jump relative, continue with n+x
// set *leave=1 for leaving again loop
//
// `ci` is the instruction word at n, read ONCE by the caller. csp_get_instr is
// NOINLINE and returns csp_instr_t by value, so every instr(st,n,fld) in here
// used to be its own call plus a spill (same trap as decl() -- see
// setup_buffer). There were thirty-five of them, all on the same n, in the
// largest function in the image. csp_eval_rule has already read the word to get
// the opcode, so passing it costs nothing and saves a re-read per instruction.
// Named ci (current instruction) and not `in`: that name is the OP_INSTATE arm.
NOINLINE int eval_op(csp_rt_t* st, int n, const csp_instr_t* ci, int* leave)
{
    // The ALU operands, loaded ONCE for every opcode instead of once per arm.
    // ci.a.y/ci.a.z are REG_BITS wide and MAX_REGS is 1 << REG_BITS, so the
    // index is in range whatever instruction format the word really holds -- a
    // load or a store just reads a register it will never look at.
    value_t y = st->es.reg[csp_instr_get_a_y(ci)];
    value_t z = st->es.reg[csp_instr_get_a_z(ci)];
    value_t x;
    // AND THE OTHER FORMATS' fields, for the same reason: every one of these is
    // read from five or six arms of the switch below, and a shift-and-mask
    // written out six times is six copies of it. Reading a field the running
    // opcode does not use costs a load; the arms that DO use it are the ones
    // that were paying for it.
    uint8_t  au   = csp_instr_get_a_u(ci);
    index_t  mx   = csp_instr_get_m_x(ci);
    index_t  mmem = csp_instr_get_m_mem(ci);
    index_t  ix_  = csp_instr_get_i_x(ci);
    ivalue_t imm  = csp_instr_get_i_imm(ci);

    switch(CSP_MASK(csp_instr_get_op(ci), CSP_OPCODE_BITS)) {
    case OP_BNOT: x.i = op_BNOT(y.i); goto store;
    case OP_NEG: x.i = op_NEG(y.i); goto store;
    case OP_MOV: x.i = op_MOV(y.i); goto store;
    case OP_NOT: x.i = op_NOT(y.i); goto store;
    case OP_CVTIF: x.f = op_CVTIF(y.i); goto store;
    case OP_CVTFI: x.i = op_CVTFI(y.f); goto store;
    case OP_FNEG: x.f = op_FNEG(y.f); goto store;
    case OP_FMOV: x.f = op_FMOV(y.f); goto store;
    case OP_ADD:
#if FVALUE_IS_FIXPOINT
    case OP_FADD:
#endif
        x.i = op_ADD(y.i, z.i); goto store;
    case OP_SUB:
#if FVALUE_IS_FIXPOINT
    case OP_FSUB:
#endif
        x.i = op_SUB(y.i, z.i); goto store;
    case OP_MUL: x.i = op_MUL(y.i, z.i); goto store;
    // The seven that read the operands' SIGN. `#variable Pi unsigned` stored the
    // right bits and then divided, compared and shifted them as if they were
    // signed: Pi = 4294967287 gave `Pi % 10` = 4294967287 (the signed -9 % 10,
    // printed back through the unsigned type) instead of 7. csp_instr_alu_t.u
    // says which arm to take; the compiler sets it when either operand's
    // declared type is unsigned (see process_op).
    //
    // DIVISION BY ZERO IS 0, and so is the remainder. A C division by zero is a
    // trap -- SIGFPE on the host, a fault on a board -- and a rule that divides
    // by a parameter nobody has set yet took the whole runtime down with it.
    // INT_MIN / -1 traps the same way on x86; it wraps instead, as + and * do.
    case OP_DIV:
	if (z.u == 0) { x.u = 0; goto store; }
	if (au) { x.u = op_DIV(y.u, z.u); goto store; }
	if (z.i == -1) { x.u = 0u - y.u; goto store; }
	x.i = op_DIV(y.i, z.i); goto store;
    case OP_REM:
	if (z.u == 0) { x.u = 0; goto store; }
	if (au) { x.u = op_REM(y.u, z.u); goto store; }
	if (z.i == -1) { x.u = 0; goto store; }
	x.i = op_REM(y.i, z.i); goto store;
    case OP_SLA: x.i = op_SLA(y.i, z.i); goto store;
    case OP_SRA:
	if (au) { x.u = op_SRA(y.u, z.u); goto store; }  // logical shift
	x.i = op_SRA(y.i, z.i); goto store;
    case OP_BAND: x.i = op_BAND(y.i, z.i); goto store;
    case OP_BOR: x.i = op_BOR(y.i, z.i); goto store;
    case OP_BXOR: x.i = op_BXOR(y.i, z.i); goto store;
    case OP_AND:  x.i = op_AND(y.i, z.i); goto store;
    case OP_OR:   x.i = op_OR(y.i, z.i); goto store;
    // The four ORDER comparisons. Their RESULT is a truth value either way
    // (CSP_TRUE/CSP_FALSE), so only the operands change arm.
    case OP_LT:
#if FVALUE_IS_FIXPOINT
    case OP_FLT:
#endif
	if (au) { x.i = op_LT(y.u, z.u); goto store; }
        x.i = op_LT(y.i, z.i); goto store;
    case OP_LTE:
#if FVALUE_IS_FIXPOINT
    case OP_FLTE:
#endif
	if (au) { x.i = op_LTE(y.u, z.u); goto store; }
        x.i = op_LTE(y.i, z.i); goto store;
    // No OP_GT/OP_GTE arms. `a > b` arrives here as `b < a` with
    // csp_instr_alu_t.swap set for the listing's benefit, so the LT arms above
    // already compute it -- and the swap bit is never read at run time.
    case OP_EQEQ:
#if FVALUE_IS_FIXPOINT
    case OP_FEQEQ:
#endif
        x.i = op_EQEQ(y.i, z.i); goto store;
    case OP_NEQ:
#if FVALUE_IS_FIXPOINT
    case OP_FNEQ:
#endif
        x.i = op_NEQ(y.i, z.i); goto store;
    case OP_FMUL: x.f = op_FMUL(y.f, z.f); goto store;
    case OP_FDIV: x.f = op_FDIV(y.f, z.f); goto store;
	//case OP_COMMA: x.i = op_COMMA(y.i, z.i); goto store;
#if !FVALUE_IS_FIXPOINT
    case OP_FADD: x.f = op_FADD(y.f, z.f); goto store;
    case OP_FSUB: x.f = op_FSUB(y.f, z.f); goto store;
    case OP_FLT:   x.i = op_FLT(y.f, z.f); goto store;
    case OP_FLTE:  x.i = op_FLTE(y.f, z.f); goto store;
    case OP_FEQEQ: x.i = op_FEQEQ(y.f, z.f); goto store;
    case OP_FNEQ:  x.i = op_FNEQ(y.f, z.f); goto store;
#endif
    default:
	// No arm: yield 0 through the store, which is what the arity-2 default
	// did. evalx's old `*leave = 1` default was unreachable -- op_info gives
	// arity 3 to exactly the opcodes evalx handled, so anything unlisted read
	// arity 0 and was skipped.
	x.i = 0;
	goto store;
    case OP_NOP:
	break;
    case OP_LD:
	st->es.reg[mx] = csp_value(st, mmem);
	break;
    case OP_LDP:
	csp_dio_get_part(st, mmem, &st->es.reg[mx],
			 csp_instr_get_m_y(ci), DIN);
	break;
    case OP_STI: {
	index_t sm = csp_instr_get_mi_mem(ci);
	value_t v;
	v.i = csp_instr_get_mi_imm(ci);
	// Sticky FAILSAFE: once the State variable holds it, only a reset leaves
	// it -- a rule that tries to set State to anything else is ignored, so a
	// flaky guard cannot bounce the device out of its safe configuration.
	// Cheap guard: the name check runs only when the slot already reads
	// FAILSAFE (rare) and the write is not re-asserting it.
	if ((v.i != STATE_FAILSAFE) &&
	    (csp_value(st, sm).i == STATE_FAILSAFE) &&
	    state_is_state_var(st, INDEX(sm)))
	    break;
	csp_set_value(st, sm, v);
	break;	
    }
    case OP_STIMP:  // same as ST, but marks reactive assignment
    case OP_ST:
	csp_set_value(st, mmem, st->es.reg[mx]);
	break;
    case OP_STP: {
	index_t mm = mmem;
	csp_dio_set_part(st, mm, st->es.reg[mx],
			 csp_instr_get_m_y(ci), DOUT);
	bitset_set(st->dset, st_index(st, mm));  // config change must commit
	st->es.anyd = CSP_TRUE;
	break;	
    }
    case OP_TMO:    // timeout(T): one bit, straight out of the timer's slot
	st->es.reg[mx].i = csp_timer_fired(st, mmem);
	break;
    case OP_CHG: {  // r |= dset[ix]  (force-true on the seed cycle)
	int i = st_index(st, mmem);
	st->es.reg[mx].i |=
	    (st->es.seed_all || bitset_tst(st->dset, i)) ? 1 : 0;
	break;
    }
    case OP_LI:
	st->es.reg[ix_].i = imm;  // sign extend
	break;
    case OP_LIU:
	st->es.reg[ix_].u = (uint16_t)imm; // zero extend
	break;
    case OP_LIH:
	st->es.reg[ix_].u |= ((uint32_t)(uint16_t)imm) << 16;
	break;
    case OP_LIFH: {   // the high half of IEEE bits, made the node's own float
	uint32_t b = ((uint32_t)(uint16_t)imm) << 16;
	if (!csp_instr_get_i_lz(ci))
	    b |= st->es.reg[ix_].u & 0xFFFF;
	st->es.reg[ix_].f = fv_from_ieee(b);
	break;
    }
    case OP_ARG:
	st->es.arg[imm] = st->es.reg[ix_];
	break;
    case OP_RULE:
	// Bare NORMAL+ rule (implicit): it has no block gate, so gate it on
	// State in {INIT, NORMAL} HERE. Sequential needs this (no gate walked);
	// reactive already gated via rule_state but re-checking is harmless. This
	// replaces the folded State==INIT||State==NORMAL that used to sit in the
	// condition -- so a bare rule quiesces in FAILSAFE/user states.
	if (csp_instr_get_r_implicit(ci)) {
	    int sv = csp_value(st, st->gsx).i;
	    if ((sv != STATE_INIT) && (sv != STATE_NORMAL)) {
		return n + csp_instr_get_r_nxt(ci);
	    }
	}
	// #disable. Keyed by the OP_RULE's OWN ip: it is the one instruction
	// every rule has exactly one of, and both dispatch paths run through it
	// (csp_react enters at rule_ip[ord], which is the condition, and falls
	// into the OP_RULE that closes it). The r.nxt jump that skips a
	// false-guard body is exactly the skip a disabled rule needs, so
	// disabling costs nothing but the test.
	if (((st->dis_ip == NULL) || !bitset_tst(st->dis_ip, n)) &&
	    st->es.reg[csp_instr_get_r_cnd(ci)].i) {
#if defined(CSP_HAVE_FIRED)
	    if ((st->fired_ip != NULL) && (st->cur <= st->fired_nq))
		bitset_set(st->fired_ip, (index_t)(st->cur * st->ps.nn + n));
#endif
	    break;
	}
	return n+csp_instr_get_r_nxt(ci);
    // nxt == 0 IS AN UNCLOSED BLOCK. The distance is patched at `#end`, and at
    // the REPL the block is open for as long as it takes to type the rules --
    // during which the cycle keeps running. Jumping zero is jumping to this
    // instruction, so the machine spins on it forever, which is what an
    // unfinished `#when X` with X false did. An unclosed block ends the cycle
    // instead: nothing after it has been written yet.
    case OP_INSTATE:  // #in block gate: skip the whole block if State != imm
	if (st->es.reg[csp_instr_get_in_x(ci)].i != csp_instr_get_in_imm(ci)) {
	    *leave = 1;
	    return csp_instr_get_in_nxt(ci) ? (n + csp_instr_get_in_nxt(ci)) : (index_t)st->ps.nn;
	}
	break;
    case OP_NINSTATE: // gate: jump past the block (#when) or into it (#in chain)
	if (st->es.reg[csp_instr_get_in_x(ci)].i == csp_instr_get_in_imm(ci)) {
	    *leave = 1;
	    return csp_instr_get_in_nxt(ci) ? (n + csp_instr_get_in_nxt(ci)) : (index_t)st->ps.nn;
	}
	break;
    case OP_SETO:
	// Point CURRENT at a NAMED object (`safe.State`) for the ONE memory
	// instruction that follows. Returns straight out rather than breaking: the
	// restore in the tail below must not fire on the instruction that armed it.
	st->es.sobj = st->cur + 1;         // remember who we were (0 = nothing armed)
	st->cur     = csp_instr_get_o_obj(ci);
	st->cbase   = st->offs[csp_instr_get_o_obj(ci)];
	return n+1;
    case OP_SETOX: {
	// Array element chosen at runtime (`P[Idx]`). Same one-shot as OP_SETO,
	// but it shifts the base by an ELEMENT instead of naming an object.
	//
	// The register holds whatever the program computed, so this is the one
	// place a wild value reaches the base. Out of range: DO NOT ARM. The
	// access that follows then lands on element 0 of the array -- wrong data,
	// but a defined read inside the arena instead of a base from beyond the
	// tables, which on a small target is a fault or silent corruption spread
	// over every later access. The error is sticky, so a bad index reports
	// once and does not spam a 50 Hz loop.
	ivalue_t ix = st->es.reg[csp_instr_get_ox_x(ci)].i;

	if ((ix < 0) || (ix >= (ivalue_t)csp_instr_get_ox_len(ci))) {
	    csp_set_error(st, ERR_INDEX_RANGE);
	    return n+1;
	}
	// `Frame[BytePos]`: the base stays, the VIEW moves. The access that
	// follows is the byte at position 0, and len was computed so that every
	// position it can be moved to is inside the buffer -- so the same
	// refusal above is the bounds check for this form too.
	if (csp_instr_get_ox_bits(ci)) {
	    st->es.bshift = (uint16_t)(ix * csp_instr_get_ox_stride(ci));
	    return n+1;
	}
	// offs[cur], not cbase: inside a module the array's index is
	// module-relative, and reading offs makes this idempotent -- two SETOX in
	// a row cannot compound the way `cbase +=` would. At global level
	// offs[0] is 0, so the base is just the element offset.
	st->es.sobj = st->cur + 1;         // arm; cur itself does not change
	st->cbase   = st->offs[st->cur] + (index_t)(ix * csp_instr_get_ox_stride(ci));
	return n+1;
    }
    case OP_NEXT: // rule is done executing
	*leave = 1;
	return n+1;
    // Identifier text, not code. Jump the payload and carry on -- which is the
    // whole reason a segment can sit mid-stream: a name is created while code is
    // being generated, so there is nowhere else to put it without renumbering
    // every jump afterwards. No *leave: nothing is being left, the run is just
    // stepped over.
    case OP_SEGMENT:
	return n + csp_instr_get_sg_num(ci) + 1;
    case OP_ENTER: // skip y + 2
	*leave = 1;
	return n+csp_instr_get_e_num(ci)+2;
    case OP_NEW:
	// Enter the object like a call -- but only during a full sweep (csp_eval:
	// non-reactive execution and the reactive SEED). csp_react dispatches
	// single rules by ip; if one reaches OP_NEW it must be a no-op, else esp
	// grows unboundedly and corrupts the struct.
	if (st->es.sweep) {
	    // The entry point comes from the module DECLARATION, not from the
	    // instruction. It used to ride along in ten bits and was truncated
	    // for any module whose body started past instruction 1023 -- see
	    // csp_instr_new_t.
	    index_t obj = csp_instr_get_n_obj(ci);
	    index_t mx  = decl(st, INDEX(obj), mq_mx);
	    index_t ent = decl(st, INDEX(mx), md_ent);
	    st->stack[st->esp].ix = n+1;      // return address
	    st->stack[st->esp].cur = st->cur;  // store current module
	    st->esp++;
	    st->cur = decl(st, INDEX(obj), mq_m);    // set current module
	    st->cbase = st->offs[st->cur];          // setup locals
	    *leave = 1;
	    return INDEX(ent)+1; // first instruction
	}
	break;
    case OP_LEAVE:
	if (st->es.sweep) {
	    if (st->esp == 0)
		return st->ps.nn; // make it stop
	    st->esp--;
	    st->cur = st->stack[st->esp].cur;
	    n = st->stack[st->esp].ix;
	    st->cbase = st->offs[st->cur];
	    *leave = 1;
	    return n;
	}
	break;
    case OP_CALL: {
	index_t idx = csp_instr_get_f_idx(ci);
	uint8_t arity;
	csp_func_fn fn = NULL;

	// Get function pointer
	if (csp_instr_get_f_usr(ci)) {
	    if (st->ufuncs && (idx < st->num_ufuncs)) {
		arity = func_arity(st->ufuncs, idx, st->ufuncs_rom);
		fn    = func_fn(st->ufuncs, idx, st->ufuncs_rom);
	    }
	}
	else {
	    if (idx < ro_byte(&csp_num_builtin_funcs)) {
		arity = func_arity(csp_builtin_funcs, idx, BUILTIN_ROM);
		fn    = func_fn(csp_builtin_funcs, idx, BUILTIN_ROM);
	    }
	}
	if (fn) {
	    value_t val = fn(st, csp_instr_get_f_avt(ci), st->es.arg, arity);
	    st->es.reg[csp_instr_get_f_x(ci)] = val;
	}
	break;
    }
    }
    // Consume a one-shot OP_SETO: the memory instruction above has had its named
    // object, so put the executing object back. A load and a branch on every
    // instruction that reaches here, which buys OP_SETO not needing a paired
    // restore instruction -- and a pair can be split by the forward jump that
    // skips a rule body (csp_instr_rule_t.nxt), leaving the base on the wrong
    // object for whatever ran next.
    if (st->es.sobj) {
	st->cur     = st->es.sobj - 1;
	st->cbase   = st->offs[st->cur];
	st->es.sobj = 0;
    }
    st->es.bshift = 0;
    return n+1;
store:
    // One store site for every ALU arm, instead of one per arm.
    st->es.reg[csp_instr_get_a_x(ci)] = x;
    return n + 1;
}


// eval until NEXT!
int csp_eval_rule(csp_rt_t* st, int n)
{
    int leave = 0;
    
    csp_stack_mark();
#if defined(USE_STATISTICS) && (USE_STATISTICS==1)
    st->num_eval_rule++;
#endif
    while(!leave) {
        // never walk past the last instruction into garbage
	if (n >= (int)st->ps.nn) 
	    return n;
#if defined(USE_STATISTICS) && (USE_STATISTICS==1)
	st->num_eval0++;
#endif
	{
	    csp_instr_t ci_;

	    csp_load_instr(st, n, &ci_);
	    n = eval_op(st, n, &ci_, &leave);
	}
    }
    return n;
}

// The heap region a dirty leaf commits: offset, and the size through *np.
//
// A view into a buffer commits the WHOLE buffer -- one field's write makes the
// frame due, which is what a CAN TPDO needs. An owner commits its own bytes,
// and gets them from the view: a SLOT is a whole value_t, an OWN is the width
// its declaration asked for.
static uint16_t leaf_region(csp_rt_t* st, csp_view_t* v, uint16_t* np)
{
    if (csp_view_get_kind(v) == VIEW_HEAP) {
	csp_buf_t* b = &st->buf[csp_view_get_buf(v)];
	*np = csp_buf_get_nbytes(b);
	return csp_buf_get_hp(b);
    }
    *np = (csp_view_get_kind(v) == VIEW_SLOT) ?
	(uint16_t)sizeof(value_t) : (uint16_t)((csp_view_get_len(v) + 8) >> 3);
    return csp_view_get_pos(v);
}

static int nonzero(const uint8_t* p, uint16_t n)
{
    while (n--)
	if (*p++)
	    return 1;
    return 0;
}

static void eset_clear(csp_rt_t* st)
{
    if (st->es.anye) {
	memset(st->eset, 0, BITSET_GROUPS(st->view_cap) * sizeof(set_group_t));
	memset(st->cset, 0, BITSET_GROUPS(st->view_cap) * sizeof(set_group_t));
    }
    st->es.anye = 0;
}

// mirror dirty leaf storage between the two heaps (everything lives in the heap)
NOINLINE static void heap_dset_copy(csp_rt_t* st, dio_t to, dio_t from)
{
    int g, i;
    set_group_t bits;

    for (g = 0; g < (int)BITSET_GROUPS(st->view_cap); g++) {
	if ((bits = st->dset[g]) == 0)
	    continue;
	i = g*BITSET_GROUP_BITS;
	while (bits) {
	    if (bits & 1) {
		csp_view_t* v = &st->view[i];
		uint16_t n;
		uint16_t hp = leaf_region(st, v, &n);
		// A #local is dirty for changed(), but it has no second copy to
		// commit to: its pos is in DLOCAL. Nor has a #constant.
		if ((csp_view_get_kind(v) != VIEW_HEAP) &&
		    (csp_view_get_flags(v) & VIEW_F_LOCAL)) {
		    bits >>= 1;
		    i++;
		    continue;
		}
		// The edge: a variable's truth before and after. It owns its
		// bytes, so any of them non-zero is true.
		if ((to == DIN) && (csp_view_get_kind(v) == VIEW_OWN)) {
		    if (nonzero(st->heap[DIN] + hp, n) !=
			nonzero(st->heap[DOUT] + hp, n)) {
			bitset_set(st->eset, i);
			st->es.anye = 1;
		    }
		    // ...and its value. Dirty is not changed: a rule may
		    // write 5 and a later one put the old value back.
		    if (memcmp(st->heap[DIN] + hp, st->heap[DOUT] + hp, n)) {
			bitset_set(st->cset, i);
			st->es.anye = 1;
		    }
		}
		memcpy(st->heap[to] + hp, st->heap[from] + hp, n);
		// Committing a change into a buffer with a TRANSPORT is what
		// makes it due for sending -- a frame, a datagram or a bus
		// write, the same rule for all three. Only a buffer can be one.
		//
		// This tested for TR_CAN, which is why a UDP buffer never went
		// out: the field changed, the commit ran, and nothing marked it
		// dirty. Everything downstream was correct and had nothing to
		// do.
		if ((to == DIN) && (csp_view_get_kind(v) == VIEW_HEAP)) {
		    csp_buf_t* b = &st->buf[csp_view_get_buf(v)];
		    if (csp_buf_get_transport(b) != TR_NONE)
			csp_buf_or_flags(st, csp_view_get_buf(v), BUF_F_DIRTY);
		}
	    }
	    bits >>= 1;
	    i++;
	}
    }
}

// undo all values (revert dirty out slots to committed values)
void csp_undo(csp_rt_t* st)
{
    if (st->es.anyd)
	heap_dset_copy(st, DOUT, DIN);
    st->es.anyd = CSP_FALSE;
    memset(st->dset, 0, BITSET_GROUPS(st->view_cap) * sizeof(set_group_t));
}

// Commit changed values to the in buffer, and nothing else. This is what
// /commit does: it makes pending `>` writes visible, and it runs OUTSIDE a
// cycle -- so it must not touch the arrival flags. It did: a frame that became
// `.rx` at the end of one cycle was cleared by the panel's /commit before the
// next cycle's rules ran, and a rule guarded on `.rx` alone never fired.
void csp_commit_values(csp_rt_t* st)
{
    eset_clear(st);             // an edge lives one cycle
#ifdef CSP_FAULTS
    csp_fault_pre(st);          // what the world wrote: X.true
#endif
    if (st->es.anyd)
	heap_dset_copy(st, DIN, DOUT);
    memset(st->dset, 0, BITSET_GROUPS(st->view_cap) * sizeof(set_group_t));
    st->es.anyd = CSP_FALSE;
#ifdef CSP_FAULTS
    csp_fault_post(st);         // what the program reads: X
#endif
}

// The end of a cycle: commit the values, and move every transport's arrival
// on by one cycle.
void csp_commit(csp_rt_t* st)
{
    index_t b;

    csp_commit_values(st);
    // Promote arrival flags across the commit. A frame received during
    // csp_input landed in the DOUT shadow, so it becomes readable only now --
    // and `.rx` has to become true now too, or a rule guarded on it would read
    // the PREVIOUS frame. One cycle of life, then gone.
    for (b = 0; b < st->nbuf; b++) {
	csp_buf_t* bp = &st->buf[b];
	uint8_t fs;
	// Every transport, not TR_CAN alone: this is what turns "arrived" into
	// "visible this cycle", and it is what makes `? Buf.rx` line up with
	// the data it describes. A UDP buffer left out here received its bytes
	// and never announced them.
	if (csp_buf_get_transport(bp) == TR_NONE)
	    continue;
	fs = csp_buf_get_flags(bp);
	fs &= ~BUF_F_RX;
	if (fs & BUF_F_RXPEND) {
	    fs = (fs & ~BUF_F_RXPEND) | BUF_F_RX;
	    // The length lands WITH the bytes. Both halves of a delivery become
	    // visible to a rule in the same cycle, which is the whole point of
	    // holding it -- see dlc_in in csp.h.
	    csp_buf_set_dlc(bp, csp_buf_get_dlc_in(bp));
	}
	csp_buf_set_flags(bp, fs);
    }
}

// run eval_rule sequentially over an instruction range [start, stop)
index_t csp_eval_range(csp_rt_t* st, index_t start, index_t stop)
{
    index_t n = start;
    index_t x = BAD_INDEX;
    st->es.sweep = 1;   // full sweep: OP_NEW/LEAVE enter/leave objects
    while(n < stop) {
	n = csp_eval_rule(st, n);
	x = n;
    }
    st->es.sweep = 0;
    return x;
}

// run eval_rule on all nodes (ROM + RAM), sequentially
index_t csp_eval(csp_rt_t* st)
{
    return csp_eval_range(st, 0, st->ps.nn);
}

// run queue until cycle boundary
index_t csp_react(csp_rt_t* st)
{
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    index_t x1 = BAD_INDEX;
    if (st->reactive && st->es.pending_cap) {
	set_group_t* cur = st->es.pending[st->es.gen];
	uint32_t ngrp = BITSET_GROUPS(st->es.pending_cap);
	uint32_t w;
	// Swap generations FIRST: whatever a rule enqueues while we run belongs to
	// the next cycle, so it must land in the other set. (The old code took a
	// snapshot of the queue tail for the same reason.)
	st->es.gen ^= 1;
	memset(st->es.pending[st->es.gen], 0, ngrp * sizeof(set_group_t));

	// Walk the set UPWARDS. A key is (ordinal << obj_shift) | obj and ordinals
	// are handed out in instruction order, so this evaluates rules in the order
	// they are written -- which is exactly what makes a later rule override an
	// earlier one. Empty words are skipped whole, so the cost follows the
	// pending work, not the key space.
	for (w = 0; w < ngrp; w++) {
	    set_group_t bits = cur[w];
	    cur[w] = 0;              // consumed: this set is the free one next cycle
	    while (bits) {
		uint32_t b = (uint32_t)__builtin_ctz(bits);
		index_t  e = (index_t)(w * BITSET_GROUP_BITS + b);
		uint8_t  obj = QENTRY_OBJ(st, e);
		index_t  ord = QENTRY_ORD(st, e);
		index_t  ip  = st->es.rule_ip[ord];
		csp_gate_mask_t sm = st->es.rule_state[ord];
		bits &= (bits - 1);              // drop the bit we just took
		// State gate at DISPATCH, not in the rule: skip a State-scoped rule
		// (#in / NORMAL+) whose block does not include the current State.
		// sm == 0 is ungated (module bodies) and always runs. This replaces
		// the per-rule State test that used to live in every rule's condition.
		if (sm) {
		    int sv = csp_value(st, st->gsx).i;
		    if ((sv < 0) || (sv >= MAX_GATE_STATES) ||
			!((csp_gate_mask_t)(1u << sv) & sm))
			continue;
		}
		// Restore the object context so a module rule's CURRENT-relative
		// field access hits the right instance (sequential does this via
		// OP_NEW; reactive skips NEW). obj 0 = global (offs[0] == 0),
		// leaving global rules unchanged.
		st->cur = obj;
		st->cbase = st->offs[obj];
		csp_eval_rule(st, ip);
		x1 = ip;
	    }
	}
    }
    return x1;
#else
    return BAD_INDEX;
#endif
}

// Run one cycle's evaluation. The transaction model makes reactive and
// sequential yield the SAME committed state -- but only when the WHOLE program
// runs in one mode. A sequential ROM re-asserts its outputs every cycle, so a
// reactive RAM rule that overrides a ROM output would lose once its trigger
// stabilizes (the RAM rule stops firing while the ROM rule keeps writing).
// Hence reactive runs only when the whole program can: no ROM (everything is
// RAM) or the ROM carries its own precomputed graph (rom_n_edg > 0). Otherwise
// fall back to full sequential, which keeps override consistent.
// INIT is a ONE-CYCLE state. At the end of a cycle spent in it, State steps to
// NORMAL by itself, so an `#in INIT` block is setup and not a loop that re-runs
// forever -- which is what it was when nothing moved State along.
//
// A rule that assigned State this cycle WINS: the step is the default for the
// case where INIT said nothing about where to go next, so `#in INIT State = red`
// still lands in red. The dirty set is what tells the two apart -- it already
// marks every leaf written this cycle, and the write is still in the DOUT shadow
// (uncommitted), so reading the committed value here cannot see it.
//
// Written through csp_set_value rather than poked into the slot, so the reactive
// graph and the dirty set stay in step and a rule watching State still wakes.
static void state_advance(csp_rt_t* st, index_t sx)
{
    value_t v;
    if (csp_value(st, sx).i != STATE_INIT)
	return;
    if (bitset_tst(st->dset, st_index(st, sx)))
	return;
    v.i = STATE_NORMAL;
    csp_set_value(st, sx, v);
}

// Every State in the program: the global one and each object's own. An object
// re-enters INIT on its own (`safe.State = INIT ? Panic`), so its INIT block has
// to be one-shot for the same reason the global one is. A module's State is the
// first declaration inside it -- see csp_parse_module, which creates it before
// anything the user wrote.
//
// The global one comes from gsx, NOT sx. This runs on every cycle, and a module
// being typed at the prompt leaves sx pointing at that module's own State,
// CURRENT-relative, until its #end. Reading -- and worse, WRITING -- through it
// mid-definition hit whatever offs[CURRENT] happened to be, which showed up as
// the REPL wedging part-way through a pasted module.
static void states_advance(csp_rt_t* st)
{
    int m;
    uint8_t save_cur   = st->cur;
    index_t save_cbase = st->cbase;

    state_advance(st, st->gsx);
    // Each object's State is addressed CURRENT-relative, so walk the objects by
    // pointing the context at them in turn -- an encoded index cannot name one.
    // Safe here and nowhere near a rule: this runs at a cycle boundary, where
    // nothing is mid-execution with a base of its own.
    // ps.nq counts what the PARSER has seen; object[]/offs[] cover what the last
    // rebuild laid out. Those agree on a cycle (csp_cycle rebuilds first), and
    // the bound keeps a half-parsed program from reading past the tables.
    for (m = 1; (m < (int)st->obj_cap) && (m <= (int)st->ps.nq); m++) {
	index_t ix = st->object[m];
	index_t mx = decl(st, INDEX(ix), mq_mx);
	// "The first declaration inside the module" is where a State is, but not
	// every module HAS one -- a data-only namespace declares no states and is
	// built without it (csp_sys_module, and csp_parse_module's no_state). Ask
	// whether member 0 really is a State instead of assuming.
	//
	// Assuming stepped INIT->NORMAL straight into whatever member 0 was:
	// `sys.Serial` read 0 on the first cycle and 1 on every one after, with
	// nothing in the program touching it.
	if (!state_is_state_var(st, INDEX(mx) + 1))
	    continue;
	csp_ctx_set(st, m);
	state_advance(st, MAKE_INDEX(CURRENT, INDEX(mx) + 1));
    }
    st->cur   = save_cur;
    st->cbase = save_cbase;
}

static int build_dis_ip(csp_rt_t* st, set_group_t* keep);

index_t csp_cycle(csp_rt_t* st)
{
    // Pick up anything added since the last rebuild. Two signals: `edited` is
    // set by the add paths, and the rule-body counter is an independent check
    // that costs one comparison and needs no scan -- it catches an emission on
    // a path that forgot to mark. Doing it here, at a cycle boundary, is the
    // only safe point: mid_reset moves every derived table.
    if (st->started && (st->edited || st->mid_stale ||
			(st->n_rule_emit != st->graph_rules)))
	csp_rebuild(st);
    // A #disable/#enable: the same rules at the same addresses, so the rules
    // that are off are marked again where the last rebuild put the table --
    // the program runs on with its values. Only a table not there yet comes
    // out of the arena; when that does not fit, the full rebuild does it.
    else if (st->started && st->dis_stale) {
	if (build_dis_ip(st, st->dis_ip) < 0) {
	    csp_clr_error(st);
	    csp_rebuild(st);
	}
    }
    // A rebuild that ran out of arena left every derived table NULL and cleared
    // `started`. Evaluating anyway read a null heap slot -- a segfault two
    // frames into states_advance, with nothing on screen to say the program had
    // outgrown the board. Refuse the cycle instead; the error is already set and
    // the driver reports it.
    if (!st->started)
	return BAD_INDEX;
#if defined(CSP_HAVE_FIRED)
    if (st->fired_ip != NULL)
	memset(st->fired_ip, 0,
	       (size_t)BITSET_GROUPS(st->ps.nn * (st->fired_nq + 1)) *
	       sizeof(set_group_t));
#endif

    // Refresh rate, over a one-second window. Here rather than in a driver so
    // the host and the board measure the same thing the same way. csp_time_ms is
    // the clock the timers use -- with --virtual-time on the host that is
    // SIMULATED time, so the number then means cycles per simulated second; on
    // hardware it is wall clock and means what it says.
    {
	uint32_t now = csp_time_ms();
	uint32_t dt  = now - st->hz_t0;
	if (dt >= 1000) {
	    st->hz = (uint16_t)(((st->cycle - st->hz_c0) * 1000UL) / dt);
	    st->hz_t0 = now;
	    st->hz_c0 = st->cycle;
	}
    }

    // A definition still being typed is not a runnable program. `#module` emits
    // an OP_ENTER whose length is patched at its `#end`, and `#in` an OP_INSTATE
    // whose skip is patched the same way; until then those offsets are zero or
    // stale and a sweep walks straight into them. Feeding a module in line by
    // line -- which is what pasting a .csp file IS -- hung the REPL part-way
    // through, on the host and on a board alike. Evaluate nothing until it
    // closes.
    //
    // AFTER the rebuild above, not before: the derived tables (heap included)
    // are laid out just past the end of instr[], so every line that emits more
    // instructions grows the code pool towards them. Skipping the rebuild as
    // well left the heap where it was, and the next leaf write landed inside the
    // module body -- one instruction came out zeroed, which /list then rendered
    // as a NOP where a call belonged.
    // "If there is a compiler, and it is part way through a module": a node
    // that cannot be typed at can never be, so it never skips a rebuild.
    if (st->cs && ((st->cs->mdef != BAD_INDEX) || (st->cs->sdef >= 0)))
	return BAD_INDEX;

    // First cycle: force OP_CHG true so every <- binding fires once and seeds
    // its initial value. Same boundary as the reactive seed sweep below.
    st->es.seed_all = (st->cycle <= 1);
    {
	index_t x;
	// What the rules print is an EVENT -- an alarm, to whoever listens on a
	// modem -- and not the answer to a command. The console tells the two
	// apart by this, and only when an SMS route is there to care.
	csp_con_ctx(CON_CTX_CYCLE);
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
	if (st->reactive && ((st->rom_nn == 0) || st->rom_nedg)) {
	    // The reactive queue is change-driven, so it starts empty. Seed it
	    // with a full sequential first cycle (csp_set_value enqueues each
	    // dependent for the next cycle); run reactively thereafter.
	    x = (st->cycle <= 1) ? csp_eval(st) : csp_react(st);
	}
	else
#endif
	    x = csp_eval(st);  // sequential ROM + RAM (override stays consistent)
	// After the rules, before the commit: the step out of INIT rides the same
	// commit as whatever INIT itself wrote, so the two are never half applied.
	states_advance(st);
	csp_con_ctx(CON_CTX_LOCAL);
	return x;
    }
}

// Walk every state slot in declaration order, newest last, calling back with
// (number, name position). States are packed CSP_STATES_PER_DECL to a block and
// filled front to back, so the running count IS the state number -- the same
// derivation state_count uses, kept in one place so the two cannot drift.
// Returns the number of states visited when the walk runs to the end.
// THE CURSOR, not a walker. csp_state_name_at(st, n) is state n's name
// position (utils/words.terms), and these four questions are loops over it.
//
// It was a function-pointer type, a walker, a struct and three visitors -- 68
// lines to ask four things about a list that has at most a couple of dozen
// entries. Each search now reads as what it is.

// State number for `name`, or -1.
NOINLINE int lookup_state(csp_rt_t* st, const tstr_t* name)
{
    int n;
    sindex_t np;

    for (n = 0; (np = csp_state_name_at(st, (index_t)n)) != 0; n++)
	if (csp_str_eq(st, np, name->ptr, name->len))
	    return n;
    return -1;
}

// Name position of state `snum`, or 0. The reverse, for listing -- and the
// cursor itself, so there is nothing left to write.
NOINLINE sindex_t state_name_pos(csp_rt_t* st, int snum)
{
    return (sindex_t)csp_state_name_at(st, (index_t)snum);
}

// lookup_state_pos is a WORD now (utils/words.terms), on the same cursor.
// Compare n bytes at a logical string position against a RAM string (memcmp-
// like: 0 == equal). Segment-aware per byte, so it is PROGMEM-safe on AVR where
// the ROM half of the string table lives in flash.
NOINLINE int csp_str_ncmp(csp_rt_t* st, sindex_t pos, const char* s, int n)
{
    int i;
    for (i = 0; i < n; i++) {
	int d = (int)csp_str_char(st, pos, i) - (uint8_t)s[i];
	if (d) return d;
    }
    return 0;
}

// True when the length-prefixed string at `pos` equals the n-byte RAM string s.
NOINLINE int csp_str_eq(csp_rt_t* st, sindex_t pos, const char* s, int n)
{
    return (csp_str_len(st, pos) == (uint8_t)n) &&
	   (csp_str_ncmp(st, pos, s, n) == 0);
}

// Same, but the reference string is in flash. Kept separate from csp_str_eq
// rather than copying the RODATA name out to a stack buffer first: the callers
// sit in /state and the disassembler, once per declaration printed.
NOINLINE int csp_str_eq_ro(csp_rt_t* st, sindex_t pos, rostring_t s, int n)
{
    int i;
    if (csp_str_len(st, pos) != (uint8_t)n)
	return 0;
    for (i = 0; i < n; i++) {
	if (csp_str_char(st, pos, i) != ro_byte((rochar*)s + i))
	    return 0;
    }
    return 1;
}

// Print the length-prefixed string at logical position `pos`, byte by byte.
NOINLINE void csp_print_str_at(csp_rt_t* st, sindex_t pos)
{
    int len = csp_str_len(st, pos);
    int i;
    for (i = 0; i < len; i++)
	csp_print_char(csp_str_char(st, pos, i));
}

// look for symbol among nodes in range [start, stop)
// A states block holds up to CSP_STATES_PER_DECL names, so a name search has to
// look at every slot -- `d.name` is only the first of them. This is what makes
// ONE namespace real: a `#states` name and a `#variable` name collide here and
// csp_new_udecl reports it, instead of both existing and the meaning of the
// token depending on which lookup a call site happens to try first.
NOINLINE static int states_block_has(csp_rt_t* st, index_t bi,
				     const tstr_t* name)
{
    int k;
    for (k = 0; k < CSP_STATES_PER_DECL; k++) {
	sindex_t np = (sindex_t)csp_states_slot(st, bi, (index_t)k);
	if ((np > 0) && csp_str_eq(st, np, name->ptr, name->len))
	    return k;
    }
    return -1;
}

NOINLINE index_t lookup_decl_in(csp_rt_t* st, const tstr_t* name,
				       int start, int stop)
{
    int i = start;
    while(i < stop) {
	csp_decl_t d;   // one read per node, not three
	csp_load_decl(st, i, &d);
	if (csp_decl_get_type(&d) == DECL_STATES) {
	    if (states_block_has(st, i, name) >= 0)
		return MAKE_INDEX(0,i);
	}
	else if ((csp_decl_get_name(&d) > 0) && csp_str_eq(st, csp_decl_get_name(&d), name->ptr, name->len))
	    return MAKE_INDEX(0,i);
	if (csp_decl_get_type(&d) == DECL_MODULE)            // skip module def
	    i += (csp_decl_get_md_n(&d)+1);                  // skip elements and END
	i++;
    }
    return BAD_INDEX;
}



// Lookup for REFERENCING a name.
// How many elements the array headed by declaration `i` has: the head plus every
// declaration above it carrying `cont`. Recovering the length by a SCAN
// is what saves storing it -- csp_variable_t has no room and there is exactly one
// decl type left to spend. The runtime never calls this; it gets the count baked
// into the SETOX. The compiler needs it to emit that count, and the listing needs
// it to print `A[3]` instead of three declarations that all claim to be A.
//
// A plain variable answers 1, which is what makes `A` and `A[0]` the same thing.
// csp_array_len is a WORD now: utils/words.terms, and either the generated C
// or micro-csp bytecode depending on the build. See src/csp_words.c.

NOINLINE index_t csp_lookup_decl(csp_rt_t* st, const tstr_t* name)
{
    // Module-body scope, and only while one is being defined -- which needs a
    // compiler to be doing the defining. An image's declarations are already
    // flat by the time this runs.
    if (st->cs && (st->cs->mdef != BAD_INDEX)) {
	index_t ix;
	// Module body first, so a local shadows a global of the same name.
	if ((ix = lookup_decl_in(st, name, INDEX(st->cs->mdef)+1, st->ps.nd))
	    != BAD_INDEX)
	    return ix;
	// Then the globals declared before this module. lookup_decl_in skips
	// other modules' bodies, so their members stay private. Without this a
	// module body could not see ANY global -- not a constant, not a timer,
	// nothing.
	return lookup_decl_in(st, name, 0, INDEX(st->cs->mdef));
    }
    return lookup_decl_in(st, name, 0, st->ps.nd);
}



// Take string segment `k` if it is not there yet.
//
// A segment is a DECL_SEGMENT header followed by CSP_STR_SEG_SLOTS payload
// slots, appended to the declaration pool. That is the whole trick: the decl
// pool is the only allocator here that hands out permanent memory LAZILY, so
// string space grows on demand without moving anything already written, and
// mem_fits() charges it against the same budget as the program.
//
// The payload's `type` nibble is a character, so nothing may walk into it --
// see decl_next().
NOINLINE int str_seg_ensure(csp_rt_t* st, unsigned k)
{
    index_t h;
    size_t want = (size_t)(CSP_STR_SEG_SLOTS + 1) * sizeof(csp_instr_t);

    if (k >= CSP_STR_MAX_SEGS)
	return -1;
    if (st->str_seg[k] != BAD_INDEX)
	return 0;                             // already taken
    if (((st->ps.nn - st->rom_nn) + CSP_STR_SEG_SLOTS + 1) >= MAX_INSTRS ||
	!mem_fits(st, want))
	return -1;
    // A segment is 132 bytes of INSTRUCTION area, so it can reach the derived
    // tables like any other emission. It used to be refused here -- the only
    // place in the program that asked the question -- which meant a name typed
    // at the prompt failed with "string space exhausted" on a board that had
    // plenty. Now it notes it like everything else and the tables move.
    csp_mid_note_instr(st, want);
    h = st->ps.nn;
    st->ps.nn = h + CSP_STR_SEG_SLOTS + 1;
    {
	// HOISTED. ram_instr_at expands to an address computed from two struct
	// members, and a write through it stops gcc reusing the result -- so a
	// run of setters recomputes it every time. See doc/AVR_CODE_SIZE.md.
	// sg_used is not set here: the memset above is what zeroes it, and the
	// header is the only slot this function writes twice.
	csp_instr_t* ip_ = ram_instr_at(st, h);

	memset(ip_, 0, (size_t)(CSP_STR_SEG_SLOTS + 1) * sizeof(csp_instr_t));
	csp_instr_set_op(ip_, OP_SEGMENT);
	csp_instr_set_sg_num(ip_, CSP_STR_SEG_SLOTS);
    }
    st->str_seg[k] = h;
    if (k >= st->nseg)
	st->nseg = (uint8_t)(k + 1);
    return 0;
}

// A string is installed as
//   [3] 'a' 'b' 'c'
// a length byte followed by that many characters, and NOTHING ELSE. There is no
// nul: the length in front is the terminator, and every reader goes through it
// (csp_str_byte(pos-1), decl_name_len, DNAME). A trailing nul was there to make
// printf easy, which is not a good enough reason -- on a 3.8-character mean
// name it was 17% of a table that is capped at 512 bytes for the whole image.
//
// The position returned is pos+1, i.e. the first CHARACTER. Position 0 is
// reserved and means "no name" (ps.strp starts at 1), which is why every reader
// tests pos before stepping back to the length byte.
NOINLINE int new_string(csp_rt_t* st, char* name, int len)
{
    sindex_t pos, next;
    sindex_t r = st->ps.strp;                 // byte offset into the segments
    sindex_t rec = (sindex_t)len + 1;         // length byte + characters

    // A record may not straddle a segment boundary: csp_str_at hands out a raw
    // pointer into one. When it will not fit in what is left, skip to the next
    // segment and leave the tail unused -- about 2% at a mean name of five
    // bytes, and it is what keeps the offset space LINEAR, so a byte offset
    // still finds its segment with a shift instead of a search.
    if (rec > CSP_STR_SEG_BYTES) {            // longer than a whole segment
	csp_set_error(st, ERR_STRING_SPACE_EXHUSTED);
	return -1;
    }
    // Skip to the next segment when the record will not fit in what is left --
    // and also when the current one came in with an IMAGE, because its slots are
    // in flash. Either way the tail is simply not used, and the header's `used`
    // is what tells a walk to jump it.
    {
	index_t h = (r >> CSP_STR_SEG_BITS) < CSP_STR_MAX_SEGS
	    ? st->str_seg[r >> CSP_STR_SEG_BITS] : BAD_INDEX;
	if ((((r & CSP_STR_SEG_MASK) + rec) > CSP_STR_SEG_BYTES) ||
	    ((h != BAD_INDEX) && (h < st->rom_nn)))
	    r = (r + CSP_STR_SEG_BYTES) & ~(sindex_t)CSP_STR_SEG_MASK;
    }

    // Two ceilings, and they bind at different times.
    //
    // BYTES: whatever the declaration pool can still give. There is no fixed
    // string buffer any more -- a segment is taken from the same budget the
    // program comes out of, so a name and an instruction compete for one pool.
    if (str_seg_ensure(st, r >> CSP_STR_SEG_BITS) < 0) {
	csp_set_error(st, ERR_STRING_SPACE_EXHUSTED);
	return -1;
    }
    // HANDLES: stored in a decl's NAMEID_BITS-wide name field, so the NUMBER of
    // strings -- ROM and RAM together -- caps at 512. Fail loudly rather than
    // truncate the field to garbage (which is exactly what the old
    // STRING_BITS-wide field did on AVR).
    if ((st->ps.nstr + 1) >= MAX_NAMEIDS) {
	csp_set_error(st, ERR_STRING_SPACE_EXHUSTED);
	return -1;
    }
    pos  = r;                                 // string position
    next = pos + rec;
    st->ps.strp = next;  // allocate
    // Record the high-water mark in the segment this landed in, so an image can
    // say how much string space it holds without a header field.
    csp_str_seg_stamp(st, st->str_seg[r >> CSP_STR_SEG_BITS], (index_t)next);
    ram_str_at(st, pos) = len;
    if (len > 0)                  // len==0 (empty string) may pass a NULL name
	memcpy(&ram_str_at(st, pos+1), name, len);
    // The handle is the COUNT, so the string just written is handle nstr. The
    // walk cache stays valid: it points into a prefix this append did not move.
    st->ps.nstr++;
    st->str_cid  = st->ps.nstr;   // and it is now the cheapest one to resume from
    st->str_cofs = pos;
    return (int)st->ps.nstr;
}

// Recount the strings and drop the walk cache.
//
// ps.nstr is a cursor, not a fact: every allocation bumps it. Anything that
// moves ps.strp from OUTSIDE new_string -- a ROM activation, an EEPROM load, a
// /clear, an undo rewinding a parse -- has changed how many strings there are
// without going through it, and a stale count hands out a handle that names a
// different string. Walking is O(n) once, against a table of a few hundred
// bytes; deriving the count is not worth a field in a saved format.
// Derive how much string space is in use from the SEGMENTS themselves.
//
// Called after anything loads instructions from outside -- an image, an EEPROM
// patch. Every segment but the last is full, so the total is that many whole
// segments plus the last one's high-water mark, which is why the header needs
// no length field for text it does not hold.
NOINLINE void csp_str_resize(csp_rt_t* st)
{
    index_t k;
    unsigned nsg = 0, last_used = 0;

    // The map first: csp_str_recount needs it to read bytes, and this walk is
    // the only thing that can find the segments after instructions arrived from
    // outside.
    memset(st->str_seg, 0xFF, sizeof(st->str_seg));
    st->nseg = 0;
    for (k = 0; k < st->ps.nn; ) {
	csp_instr_t ci;
	csp_load_instr(st, k, &ci);
	if (csp_instr_get_op(&ci) == OP_SEGMENT) {
	    if (st->nseg < CSP_STR_MAX_SEGS)
		st->str_seg[st->nseg++] = k;
	    k += csp_instr_get_sg_num(&ci) + 1;
	    continue;
	}
	k++;
    }
    for (k = 0; k < st->ps.nn; ) {
	csp_instr_t ci;
	csp_load_instr(st, k, &ci);
	if (csp_instr_get_op(&ci) == OP_SEGMENT) {
	    nsg++;
	    last_used = csp_instr_get_sg_used(&ci);
	    k += csp_instr_get_sg_num(&ci) + 1;
	    continue;
	}
	k++;
    }
    st->ps.strp = nsg ? ((nsg - 1) * CSP_STR_SEG_BYTES + last_used) : 0;
}

NOINLINE void csp_str_recount(csp_rt_t* st)
{
    sindex_t ofs = 0;
    uint32_t n = 0;
    index_t i;

    // The SEGMENT MAP first, because the count below reads bytes through it.
    // Rebuilt by scanning the declaration table for DECL_SEGMENT headers, in
    // order: segment k is the kth one found, and that is what makes the map
    // recoverable at all -- an undo rewinds ps.nd past some of them, an EEPROM
    // load appends new ones, and neither writes the map itself.
    // 0xFF fill, i.e. BAD_INDEX: instruction index 0 is a perfectly good place
    // for a segment (an empty program's first name lands there), so 0 cannot
    // mean "not taken".
    memset(st->str_seg, 0xFF, sizeof(st->str_seg));
    st->nseg = 0;
    for (i = 0; i < st->ps.nn; ) {
	csp_instr_t ci;
	csp_load_instr(st, i, &ci);
	if (csp_instr_get_op(&ci) == OP_SEGMENT) {
	    if (st->nseg < CSP_STR_MAX_SEGS)
		st->str_seg[st->nseg++] = i;
	    i += csp_instr_get_sg_num(&ci) + 1;
	    continue;
	}
	i++;
    }

    while (ofs < (sindex_t)st->ps.strp) {
	ofs = csp_str_skip_fill(st, ofs);
	if (ofs >= (sindex_t)st->ps.strp)
	    break;
	ofs += csp_str_byte(st, ofs) + 1;
	n++;
    }
    st->ps.nstr  = n;
    st->str_cid  = 0;         // cold
    st->str_cofs = 0;

    // Re-stamp the last segment's high-water mark from ps.strp.
    //
    // An undo rewinds ps.nn and ps.strp, but a segment that SURVIVES the rewind
    // still carries the `used` it had before -- and that is what a walk (and a
    // saved image) reads to find the end of the text. Left alone it reports
    // names that were just taken back.
    if (st->nseg && st->ps.strp)
	csp_str_seg_stamp(st, st->str_seg[(st->ps.strp - 1) >> CSP_STR_SEG_BITS],
			  (index_t)st->ps.strp);
}

// Find a string in string buffer (ROM + RAM, by logical position)
NOINLINE int lookup_string(csp_rt_t* st, char* name, int name_len)
{
    int ofs = 0;      // byte offset of the length byte
    int h = 1;        // and the handle of the string there
    while (ofs < (int)st->ps.strp) {
	int len;
	ofs = (int)csp_str_skip_fill(st, (sindex_t)ofs);
	if (ofs >= (int)st->ps.strp)
	    break;
	len = csp_str_byte(st, ofs);
	if (csp_str_eq(st, h, name, name_len))
	    return h;
	ofs += (len+1);   // the length byte, then the characters
	h++;
    }
    return -1;
}

// True if `add` more arena bytes still fit inside the usable budget. Used bytes
// = RAM instructions + RAM declarations; this is the byte-level cap that now
// binds before (or alongside) the index-count caps.
// THE MIDDLE IS NOT IN THE BUDGET, and that is the hole these two close.
//
// The pool holds three things: instructions growing UP from 0, declarations
// growing DOWN from the top, and the derived tables in between -- placed ONCE
// per rebuild by csp_mid_reset, at wherever the ends happened to be. mem_fits
// weighs instructions against declarations and says nothing about the tables,
// so either end could walk straight into them and nothing anywhere noticed.
// The header two thousand lines up says "mem_fits() keeps the ends out of it",
// which is what it was believed to do and never did.
//
// What that cost: the tables are the view, the heap, the buffer table and the
// reactive graph -- so a program's VALUES and its NAMES landed on top of each
// other, differently every time, and a walk through a half-overwritten graph
// hung the board. Two ordinary things reached it. A rule long enough to emit
// more than the headroom's worth of instructions did it inside one line; and a
// PAUSED session did it with any number of rules, because the rebuild that
// would have moved the tables happens at the top of a cycle and a paused
// session has none.
//
// str_seg_ensure used to carry this check on its own, for its one caller. That
// is why a string was the shape that showed it first.
//
// The tables YIELD. They are derived from the declarations and cost only time
// to rebuild, so the write goes through and the layout is marked void.
NOINLINE void csp_mid_note_instr(csp_rt_t* st, size_t add)
{
    size_t ib = (size_t)(st->ps.nn - st->rom_nn) * sizeof(csp_instr_t);

    if ((st->mid_base > 0) && (CSP_A8(ib + add + CSP_SCRATCH) > st->mid_base))
	st->mid_stale = 1;
}

// The mirror, for the end that grows down. `mid` rather than `mid_end` is the
// LIVE top of the tables: mid_end is where they were allowed to reach, mid is
// where they actually do.
NOINLINE void csp_mid_note_decl(csp_rt_t* st, size_t add)
{
    size_t db = (size_t)(st->ps.nd - st->rom_nd) * sizeof(csp_decl_t);

    if ((st->mid > 0) &&
	(st->mem_limit < (db + add + CSP_SCRATCH + st->mid)))
	st->mid_stale = 1;
}

NOINLINE int mem_fits(csp_rt_t* st, size_t add)
{
    size_t ib = (size_t)(st->ps.nn - st->rom_nn) * sizeof(csp_instr_t);
    size_t db = (size_t)(st->ps.nd - st->rom_nd) * sizeof(csp_decl_t);
    return (ib + db + add) <= st->mem_limit;
}

NOINLINE static index_t next_decl_index(csp_rt_t* st)
{
    index_t ix;
    // ps.nd is a LOGICAL count (ROM base + RAM); RAM storage is ram_decl[local].
    // Two caps: the index encoding (MAX_DECLS) and the arena byte budget.
    if ((st->ps.nd - st->rom_nd) >= MAX_DECLS || !mem_fits(st, sizeof(csp_decl_t))) {
	csp_set_error(st, ERR_TOO_MANY_DECLARATIONS);
	return BAD_INDEX;
    }
    csp_mid_note_decl(st, sizeof(csp_decl_t));
    ix = MAKE_INDEX(0, st->ps.nd);
    st->ps.nd++;
    return ix;
}

// install a new decl (default to INTEGER 32 bit

NOINLINE index_t csp_new_decl(csp_rt_t* st, const tstr_t* name, decl_t type,
			      int sys)
{
    index_t ix;
    int i, pos;

    if ((ix = next_decl_index(st)) == BAD_INDEX)
	return BAD_INDEX;
    pos = 0;
    if (name != NULL) {
	if ((pos = new_string(st, name->ptr, name->len)) < 0)
	    return BAD_INDEX;
    }
    i = INDEX(ix);
    // Clear the slot before filling it. The pool is REUSED -- a /clear, a ROM
    // load or a parse rollback rewinds ps.nd and the next declaration lands on
    // physical storage the previous one wrote -- and this only sets four of the
    // common fields, so every other bit was inherited from whatever was there.
    //
    // That was harmless while every arm wrote all of its own fields. It stopped
    // being harmless with DECL_STATES, which uses bits 26..31 as the low six of
    // name3: a states block holding FAILSAFE (string position 23 == 0b010111)
    // left bound = 1 behind, and the next variable to take that slot was set up
    // as a bit-field view into a buffer instead of getting storage of its own.
    // It read 0 whatever its initialiser said.
    {
	// One pointer for the whole run, memset included -- ram_decl_at is an
	// address computed from two struct members, and a write through it
	// stops gcc reusing it. See doc/AVR_CODE_SIZE.md.
	csp_decl_t* dp_ = ram_decl_at(st, i);

	memset(dp_, 0, sizeof(csp_decl_t));
	csp_decl_set_type(dp_, type);
	csp_decl_set_name(dp_, pos);
	csp_decl_set_res(dp_, MAKE_RES(8*sizeof(value_t)));
	csp_decl_set_vt(dp_, V_INTEGER);
    }
    return i;
}

// Build reactive dependency graph: declaration -> rules that depend on it
// When a declaration changes, we enqueue all rules that read from it (via LD)
// --- middle-region bump allocator ------------------------------------------
// Reset the middle to the gap between the code growing in from both ends. Called
// once per csp_rebuild; every derived table is then handed out from here, so a
// rebuild simply forgets the old layout instead of freeing eleven blocks.
NOINLINE void csp_mid_reset(csp_rt_t* st)
{
    size_t ib = (size_t)(st->ps.nn - st->rom_nn) * sizeof(csp_instr_t);
    size_t db = (size_t)(st->ps.nd - st->rom_nd) * sizeof(csp_decl_t);
    // ONE STRING SEGMENT OF HEADROOM above the instructions, on top of the
    // scratch. It is no longer what keeps the tables safe -- csp_mid_note_instr
    // does that, for every emission rather than for strings alone -- but it is
    // still worth its 132 bytes: it absorbs the common small growth so an
    // ordinary line does not cost a relayout.
    st->mid_base = CSP_A8(ib + CSP_SCRATCH
			  + (CSP_STR_SEG_SLOTS + 1) * sizeof(csp_instr_t));
    st->mid      = st->mid_base;
    st->mid_full = 0;
    st->mid_stale = 0;
    // The decl end grows DOWN from the top of the pool, so the middle must stop
    // short of it. Guard the subtraction: a program that already fills the pool
    // leaves no middle at all rather than wrapping to a huge end.
    if (st->mem_limit > (db + CSP_SCRATCH + st->mid_base))
	st->mid_end = st->mem_limit - db - CSP_SCRATCH;
    else
	st->mid_end = st->mid_base;
}

// Hand out `n` bytes from the middle, 8-aligned so every table start is aligned
// regardless of what preceded it. NULL when the middle is exhausted -- the caller
// reports it, and mid_full makes the reason visible in /memory rather than
// looking like a mysterious out-of-memory.
NOINLINE void* csp_mid_alloc(csp_rt_t* st, size_t n)
{
    void* p;
    n = CSP_A8(n ? n : 1);
    if ((st->mid + n) > st->mid_end) {
	st->mid_full = 1;
	return NULL;
    }
    p = st->mem + st->mid;
    st->mid += n;
    memset(p, 0, n);
    return p;
}

#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
// If `ip` is a #in block gate -- LD State ; NINSTATE* ; INSTATE (open_in_block)
// -- return the ip just PAST it (the block's first real instruction); else `ip`
// unchanged. The reactive entry point must skip the gate: csp_react runs a rule
// with ONE csp_eval_rule call, but a gate jumps by `return n+nxt` (INSTATE skips,
// NINSTATE enters), which would END the call before the body ran. The block's
// State membership is enforced at dispatch instead (see csp_react); sequential
// still walks the gate linearly.
NOINLINE static int skip_gate(csp_rt_t* st, int ip, int hi)
{
    // Only a GLOBAL-State gate (LD reads st->gsx). A module's own #in gates on
    // the object's per-instance State (a different decl); those keep their gate
    // at the reactive entry and are handled the old way (their INSTATE falls
    // through).
    //
    // The run-skipping loop that used to be written out here read its opcode
    // out of a csp_instr_t BEFORE csp_load_instr filled it, so it tested stack
    // garbage and left after one step. The walk is gate_end now -- the same
    // phrases gate_is_in is built from, in utils/words.terms.
    if (ip + 1 >= hi)               // keeps the original short-circuit: no
	return ip;                  // instruction read when the range is short
    if (!csp_is_gate_ld(st, (index_t)ip))
	return ip;
    return (int)csp_gate_end(st, (index_t)(ip + 1), (index_t)hi);
}

// True if instruction i is a #in block gate's LD State (LD st->gsx immediately
// before an INSTATE/NINSTATE). That LD belongs to the gate, not to a rule's data
// dependencies -- csp_csr adds the State edge per gated rule from rule_state.
// is_gate_ld is a WORD now (utils/words.terms), and skip_gate shares it.
#define is_gate_ld(st, i) csp_is_gate_ld((st), (index_t)(i))

// csp_csr pass 3: add the State -> `ord` edge for a State-gated rule, with the
// same consecutive-duplicate dedup the instruction fills use. Paired with the
// per-gated-ordinal count in pass 1.
NOINLINE static void add_state_edge(csp_rt_t* st, index_t* wr, int ord)
{
    index_t sd = INDEX(st->gsx);
    if (st->es.rule_state[ord] && (sd < st->ps.nd) &&
	((wr[sd] == st->es.ofs[sd]) || (st->es.edg[wr[sd]-1] != (index_t)ord)))
	st->es.edg[wr[sd]++] = (index_t)ord;
}

// Number the rule bodies of instruction range [lo,hi) in scan order, continuing
// from ordinal `ord`. A body starts at the range base (code before any NEXT/ENTER
// belongs to it -- csp_csr seeds current_rule with the base for exactly that
// reason) and again after every NEXT/ENTER. Fills rule_ip[ord] = ip when given a
// table, otherwise just counts. Returns the next free ordinal. rule_ip is the
// reactive entry point, so it points PAST any block gate at the body start.
//
// Calling this on [0,rom_nn) reproduces the ordinals a baked rom_edg holds: the
// dump ran this same walk over the same instructions with rom_nn == 0.
NOINLINE static int number_rules(csp_rt_t* st, int lo, int hi,
				 index_t* rule_ip, int ord)
{
    int i;
    if (rule_ip != NULL) rule_ip[ord] = skip_gate(st, lo, hi);
    ord++;                              // the implicit body at the range base
    for (i = lo; i < hi; i++) {
	opcode_t o = csp_iop(st, i);
	if ((o == OP_NEXT) || (o == OP_ENTER)) {
	    if (rule_ip != NULL) rule_ip[ord] = skip_gate(st, i+1, hi);
	    ord++;
	}
    }
    return ord;
}

// If `ip` is a #in block gate, return the OR of its states as a bitmask (bit
// snum) and set *bend to the ip past the block; else return 0 (and leave *bend).
NOINLINE static csp_gate_mask_t gate_mask(csp_rt_t* st, int ip, int hi, int* bend)
{
    // Global-State gates only (see skip_gate): an object's own #in gates on its
    // per-instance State, which this global-State mask cannot represent.
    csp_instr_t g, g1;

    if (ip + 1 >= hi)                   // as in skip_gate: short range, no read
	return 0;
    csp_load_instr(st, ip, &g);
    csp_load_instr(st, ip+1, &g1);
    if ((csp_instr_get_op(&g) == OP_LD) && (csp_instr_get_m_mem(&g) == st->gsx) &&
	((csp_instr_get_op(&g1) == OP_NINSTATE) || (csp_instr_get_op(&g1) == OP_INSTATE))) {
	csp_gate_mask_t m = 0;
	int j = ip + 1;
	while (j < hi) {
	    csp_instr_t gj;
	    csp_load_instr(st, j, &gj);
	    if (csp_instr_get_op(&gj) != OP_NINSTATE)
		break;
	    m |= (csp_gate_mask_t)(1u << csp_instr_get_in_imm(&gj));
	    j++;
	}
	if (j < hi) {
	    csp_instr_t gj;
	    csp_load_instr(st, j, &gj);
	    if (csp_instr_get_op(&gj) == OP_INSTATE) {
		m |= (csp_gate_mask_t)(1u << csp_instr_get_in_imm(&gj));
		*bend = j + csp_instr_get_in_nxt(&gj);
	    }
	}
	return m;
    }
    return 0;
}

// True if the body starting at `ip` is a bare NORMAL+ rule (its OP_RULE carries
// the implicit flag). Scans only within the body (up to the closing NEXT).
// body_implicit is a WORD now (utils/words.terms).
#define body_implicit(st, ip, hi) csp_body_implicit((st), (index_t)(ip), (index_t)(hi))

// Fill rule_state[ord] with each rule body's State membership mask, mirroring
// number_rules' ordinal walk. The mask is the enclosing #in block's states
// (gate_mask), or {INIT,NORMAL} for a bare NORMAL+ rule (body_implicit), or 0
// for an ungated rule (module bodies, run whenever their object is active). This
// is what csp_react gates on -- so no per-rule State test lives in the stream.
NOINLINE static int number_rule_states(csp_rt_t* st, int lo, int hi,
				       csp_gate_mask_t* rs, int ord)
{
    const uint16_t normal_plus =
	(uint16_t)((1u << STATE_INIT) | (1u << STATE_NORMAL));
    uint16_t mask = 0;
    int bend = -1, i;

    mask = gate_mask(st, lo, hi, &bend);
    rs[ord] = body_implicit(st, lo, hi) ? normal_plus : mask;
    ord++;
    for (i = lo; i < hi; i++) {
	opcode_t o = csp_iop(st, i);
	if ((o == OP_NEXT) || (o == OP_ENTER)) {
	    int p = i + 1;
	    uint16_t gm;
	    if ((bend >= 0) && (p >= bend)) { mask = 0; bend = -1; }
	    gm = gate_mask(st, p, hi, &bend);
	    if (gm) mask = gm;
	    rs[ord] = body_implicit(st, p, hi) ? normal_plus : mask;
	    ord++;
	}
    }
    return ord;
}
#endif

// 0, or -1 with ERR_OUT_OF_MEMORY set when a table did not fit.
//
// SIX FAILURE POINTS, and every one used to be a bare `return` out of a void
// function. Nothing propagated: the caller could not tell a laid-out graph from
// no graph, a graph from one with no edges, or either from one with no pending
// set -- and all three mean the same thing at the prompt, which is that a rule
// is accepted, listed, and never fires.
//
// WHY THAT NEVER SHOWED. csp_rt_start runs straight after, out of the same
// exhausted bump, and fails too -- so csp_rebuild returned -1 regardless and the
// operator was told. That is arithmetic, not design: rt_start CLEARS mid_full at
// its top, so a failure here leaves no record at all, and the day rt_start's
// tables are smaller than the csr table that did not fit, the rebuild reports
// success with no graph. Three program shapes were swept against -m on the host
// (few leaves/many rules, many leaves/wide rules, and the plain case) without
// constructing it, so this is a latent hazard rather than a live bug -- but it
// is one that costs a return value to close and is unfindable if it ever opens.
//
// ERR_OUT_OF_MEMORY is the code its own comment in csp.h already describes: the
// arena could not hold the program's derived tables, the reactive graph being
// one of them.
int csp_csr(csp_rt_t* st)
{
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    int i;
    int r_rom = 0;                 // ordinals [0,r_rom) belong to baked ROM rules
    int current_rule = -1;
    int ord = 0;                   // ordinal of the rule body being scanned
    int next_ord = 0;              // next ordinal to hand out
    index_t* wr;                   // pass-3 write cursors (into the idg block)
    // timeout(T)/elapsed(T)/... pass the timer as an immediate index (LI -> ARG
    // -> CALL), not an OP_LD, so track LI values per register and per arg slot to
    // recover the timer a CALL depends on and give it a graph edge.
    index_t reg_imm[MAX_REGS];
    index_t arg_imm[MAX_ARGS];
    int n = st->ps.nd;             // graph nodes = declarations

    // Size the graph to the actual node/edge counts. idg[n], ofs[n+1] and the
    // pass-3 write cursors wr[n] share one bump block (idg is its base). edg is
    // sized after the counting pass. Nothing is freed -- csp_rebuild resets the
    // middle. wr used to be an index_t[MAX_DECLS] local -- 4K of stack at
    // DECL_BITS=11, and the last thing dimensioned by that width.
    st->es.edg = NULL;
    st->es.graph_n = 0;               // enq skips the graph until it is fully built
    st->es.idg = (index_t*)csp_mid_alloc(st, (size_t)(n + (n+1) + n) * sizeof(index_t));
    if (st->es.idg == NULL) {                 // middle full: no graph at all
	st->es.ofs = NULL;
	csp_set_error(st, ERR_OUT_OF_MEMORY);
	return -1;
    }
    st->es.ofs = st->es.idg + n;
    wr      = st->es.ofs + (n+1);

    // Number every rule body 0..n_rule-1 and build the ordinal -> ip map. ROM
    // first (so its ordinals match what rom_edg was baked with), then RAM.
    st->es.rule_ip = NULL;
    st->es.rule_state = NULL;
    st->es.n_rule = 0;
    {
	int nr;
	if (st->rom_nn > 0)
	    r_rom = number_rules(st, 0, st->rom_nn, NULL, 0);
	nr = number_rules(st, st->rom_nn, st->ps.nn, NULL, r_rom);
	st->es.rule_ip = (index_t*)csp_mid_alloc(st, (size_t)nr * sizeof(index_t));
	if (st->es.rule_ip == NULL) {         // middle full: no ordinal map
	    st->es.ofs = NULL;
	    csp_set_error(st, ERR_OUT_OF_MEMORY);
	    return -1;
	}
	if (st->rom_nn > 0)
	    number_rules(st, 0, st->rom_nn, st->es.rule_ip, 0);
	number_rules(st, st->rom_nn, st->ps.nn, st->es.rule_ip, r_rom);
	// Parallel: each ordinal's State membership mask (gates reactive dispatch).
	st->es.rule_state = (uint16_t*)csp_mid_alloc(st, (size_t)nr * sizeof(uint16_t));
	if (st->es.rule_state == NULL) {      // middle full: no State masks
	    st->es.ofs = NULL;
	    csp_set_error(st, ERR_OUT_OF_MEMORY);
	    return -1;
	}
	if (st->rom_nn > 0)
	    number_rule_states(st, 0, st->rom_nn, st->es.rule_state, 0);
	number_rule_states(st, st->rom_nn, st->ps.nn, st->es.rule_state, r_rom);
	st->es.n_rule = (index_t)nr;
    }

    // Size the two pending sets to the (ordinal, object) key space. Two things
    // keep it small. Keying by ORDINAL rather than raw ip: by ip the space would
    // be MAX_INSTRS wide per object and almost all holes, since only rule bodies
    // can ever be pending. And sizing the object field to the objects that EXIST
    // rather than to OBJ_BITS: a program with none gets a 0-bit field (one slot
    // per rule) instead of reserving all 32.
    // On failure pending_cap stays 0 and csp_enq drops the mark. That leaves a
    // graph nothing can enqueue into, which is reactive doing NOTHING -- so it
    // is reported like the rest rather than left to be inferred.
    {
	size_t bits, grp;
	st->es.obj_shift = 0;
	while ((1u << st->es.obj_shift) < (unsigned)(st->ps.nq + 1))
	    st->es.obj_shift++;
	bits = (size_t)st->es.n_rule << st->es.obj_shift;
	grp  = BITSET_GROUPS(bits);
	st->es.pending[0] = (set_group_t*)csp_mid_alloc(st, grp * sizeof(set_group_t));
	st->es.pending[1] = (set_group_t*)csp_mid_alloc(st, grp * sizeof(set_group_t));
	if (!st->es.pending[0] || !st->es.pending[1]) {
	    st->es.pending_cap = 0;
	    st->es.gen = 0;
	    csp_set_error(st, ERR_OUT_OF_MEMORY);
	    return -1;
	}
	st->es.pending_cap = (uint32_t)bits;
	st->es.gen = 0;
    }

    // Clear in-degree counts
    memset(st->es.idg, 0, n * sizeof(index_t));
    memset(reg_imm, 0, sizeof(reg_imm));
    memset(arg_imm, 0, sizeof(arg_imm));

    // Pass 1: Count how many rules depend on each declaration
    // A rule depends on a declaration if it contains an LD from that declaration
    // Only RAM rules go into the runtime graph; ROM rules run sequentially (or
    // from their own baked graph). Scan from the RAM instruction base.
    current_rule = st->rom_nn;
    for (i = st->rom_nn; i < st->ps.nn; i = instr_next(st, i)) {
	csp_instr_t ci;   // one read per instruction
	csp_load_instr(st, i, &ci);
	switch (csp_instr_get_op(&ci)) {
	case OP_RULE:
	    current_rule = -1;
	    break;
	case OP_NEXT:
	    current_rule = i+1;
	    break;
	case OP_LD:
	case OP_CHG:
	    if ((current_rule >= 0) && !is_gate_ld(st, i)) {
		index_t mem = INDEX(csp_instr_get_m_mem(&ci));
		if (mem < st->ps.nd) {
		    st->es.idg[mem]++;
		}
	    }
	    break;
	case OP_LI:
	case OP_LIU:
	    reg_imm[csp_instr_get_i_x(&ci)] = (index_t)csp_instr_get_i_imm(&ci);
	    break;
	case OP_ARG:
	    arg_imm[csp_instr_get_i_imm(&ci)] = reg_imm[csp_instr_get_i_x(&ci)];
	    break;
	case OP_CALL:   // timer args (timeout(T), ...) become timer -> rule edges
	    if (current_rule >= 0) {
		uint16_t avt = csp_instr_get_f_avt(&ci);
		int a;
		for (a = 0; a < MAX_ARGS; a++) {
		    if (((avt >> (a*4)) & 0xf) == V_TIMER) {
			index_t mem = INDEX(arg_imm[a]);
			if (mem < st->ps.nd)
			    st->es.idg[mem]++;
		    }
		}
	    }
	    break;
	case OP_ENTER:
	    current_rule = i+1;
	    break;
	case OP_LEAVE:
	    current_rule = -1;  // reset at module boundaries
	    break;
	default:
	    break;
	}
    }
    // State dependency for every State-gated RAM rule 
    // edge (gate LD skipped above). One per gated ordinal; over-counting is fine,
    // pass 3 leaves holes (see below).
    {
	index_t sd = INDEX(st->gsx);
	int o;
	if (sd < st->ps.nd)
	    for (o = r_rom; o < (int)st->es.n_rule; o++)
		if (st->es.rule_state[o])
		    st->es.idg[sd]++;
    }

    // Pass 2: Calculate offsets into edge array
    st->es.ofs[0] = 0;
    for (i = 0; i < st->ps.nd; i++) {
	st->es.ofs[i+1] = st->es.ofs[i] + st->es.idg[i];
    }

    // Now the total edge count is known -> size edg exactly. It comes out zeroed
    // because pass 3 leaves HOLES: pass
    // 1 counts every reference but pass 3 drops consecutive duplicates, so decl i
    // fills only [ofs[i], ofs[i]+idg[i]) and the rest of its span stays unwritten.
    // enq_elist reads only the filled part, but csp_dump_code bakes the whole
    // array into rom_edg -- leaving it uninitialised put heap garbage in flash.
    {
	size_t edges = st->es.ofs[st->ps.nd];
	st->es.edg = (index_t*)csp_mid_alloc(st, (edges ? edges : 1) * sizeof(index_t));
	if (st->es.edg == NULL) {         // middle full: a graph with no edges,
	    csp_set_error(st, ERR_OUT_OF_MEMORY);   // which propagates nothing
	    return -1;
	}
    }

    // Pass 3: Fill in rule ORDINALS for each declaration. edg stores the ordinal,
    // not the ip, so csp_enq needs no lookup (and dumping bakes rom_edg with the
    // same numbering). `ord` walks in lockstep with current_rule, matching the
    // order number_rules handed ordinals out in: the implicit body at the RAM
    // base first (r_rom), then one per NEXT/ENTER.
    memcpy(wr, st->es.ofs, st->ps.nd * sizeof(index_t));
    memset(reg_imm, 0, sizeof(reg_imm));
    memset(arg_imm, 0, sizeof(arg_imm));

    // Only RAM rules go into the runtime graph; ROM rules run sequentially (or
    // from their own baked graph). Scan from the RAM instruction base.
    current_rule = st->rom_nn;
    ord = r_rom;
    next_ord = r_rom + 1;
    add_state_edge(st, wr, ord);        // the implicit body at the RAM base
    for (i = st->rom_nn; i < st->ps.nn; i = instr_next(st, i)) {
	csp_instr_t ci;   // one read per instruction
	csp_load_instr(st, i, &ci);
	switch (csp_instr_get_op(&ci)) {
	case OP_RULE:
	    current_rule = -1;
	    break;
	case OP_NEXT:
	    current_rule = i+1;
	    ord = next_ord++;
	    add_state_edge(st, wr, ord);    // State edge first, so a user State
	    break;                          // read in the condition dedups against it
	case OP_LD:
	case OP_CHG:
	    if ((current_rule >= 0) && !is_gate_ld(st, i)) {
		index_t mem = INDEX(csp_instr_get_m_mem(&ci));
		if (mem < st->ps.nd &&
		    (wr[mem] == st->es.ofs[mem] || st->es.edg[wr[mem]-1] != ord))
		    st->es.edg[wr[mem]++] = ord;
	    }
	    break;
	case OP_LI:
	case OP_LIU:
	    reg_imm[csp_instr_get_i_x(&ci)] = (index_t)csp_instr_get_i_imm(&ci);
	    break;
	case OP_ARG:
	    arg_imm[csp_instr_get_i_imm(&ci)] = reg_imm[csp_instr_get_i_x(&ci)];
	    break;
	case OP_CALL:   // timer args (timeout(T), ...) become timer -> rule edges
	    if (current_rule >= 0) {
		uint16_t avt = csp_instr_get_f_avt(&ci);
		int a;
		for (a = 0; a < MAX_ARGS; a++) {
		    if (((avt >> (a*4)) & 0xf) == V_TIMER) {
			index_t mem = INDEX(arg_imm[a]);
			if (mem < st->ps.nd &&
			    (wr[mem] == st->es.ofs[mem] || st->es.edg[wr[mem]-1] != ord))
			    st->es.edg[wr[mem]++] = ord;
		    }
		}
	    }
	    break;
	case OP_ENTER:  // start of object
	    current_rule = i+1;
	    ord = next_ord++;
	    break;
	case OP_LEAVE:  // end of object
	    current_rule = -1;
	    break;
	default:
	    break;
	}
    }
    // Compact. Pass 1 counts every reference but pass 3 keeps only distinct
    // consecutive ones, so each decl's span ends in unwritten holes. Slide the
    // edges down and rebuild ofs/idg dense: enq_elist gets a tighter walk, edg
    // shrinks to the real edge count, and csp_dump_code (which bakes the whole
    // [0,ofs[nd]) span into rom_edg) no longer emits hole padding.
    // Safe in place: the new write cursor never overtakes the read base, since
    // every decl's deduplicated count is <= the counted one.
    {
	index_t w = 0;
	for (i = 0; i < st->ps.nd; i++) {
	    index_t base = st->es.ofs[i];             // read BEFORE overwriting it
	    index_t cnt  = wr[i] - base;           // edges pass 3 actually wrote
	    index_t j;
	    st->es.ofs[i] = w;
	    for (j = 0; j < cnt; j++)
		st->es.edg[w++] = st->es.edg[base+j];
	    st->es.idg[i] = cnt;
	}
	st->es.ofs[st->ps.nd] = w;
	// Give the holes back. edg is the last thing bumped so far, so the cursor
	// can simply be rewound over them -- a bump allocator can free its top.
	st->mid = (size_t)((uint8_t*)st->es.edg - st->mem) + CSP_A8((size_t)w * sizeof(index_t));
    }
    st->es.graph_n = n;   // graph is complete: enq may now read it for ix < n

#else
    (void)st;
#endif
    return 0;
}

// The section pointers of one image, derived from its base. The runtime never
// names an image's struct type -- it takes the base and works in offsets, so
// the same code loads rom, a FAILSAFE, or a copy someone flashed onto a spare
// page. Two ways to fill it in: from the header (fast) or by walking the
// section prologues (when the header is the casualty).
/* img_p_t now lives in csp.h -- csp_rt_t holds one (rom_p). */

static void img_from_hdr(const uint8_t* base, const csp_image_header_t* h,
			 img_p_t* p)
{
    p->str    = (const char*)      (base + h->ofs_str);
    p->decl   = (const csp_decl_t*)(base + h->ofs_decl);
    p->instr  = (const csp_instr_t*)(base + h->ofs_instr);
    p->idg    = (const index_t*)   (base + h->ofs_idg);
    p->ofs    = (const index_t*)   (base + h->ofs_ofs);
    p->edg    = (const index_t*)   (base + h->ofs_edg);
}

// Walk the section prologues and fill in what is found. Touches NOTHING in the
// header -- the first section starts at sizeof(csp_image_header_t), each
// prologue says what follows and how many bytes it is, and the next prologue is
// right after. This is what makes a rotten header survivable: the offsets it
// carries are the fast path, not the only path.
//
// An UNKNOWN tag is skipped, not fatal -- `len` is in bytes precisely so a
// reader can step over a section it does not understand. That is what lets this
// walk survive an image written by a later generator.
//
// Bounded by CSP_SECT_MAXWALK prologues and by a length that has to advance, so
// a corrupt prologue stops the walk instead of running away through flash.
// ---------------------------------------------------------------------------
// ROM HEADER RECOVERY -- optional, see CSP_ROM_RECOVER in csp_config.h.
//
// Everything down to the end of rom_scan_state exists for ONE case: crc_hdr is
// damaged but the sections themselves are whole. Then the header's counts, CRCs
// and offsets are all suspect, so the offsets are recovered by walking the
// section prologues and each section proves itself through its own end marker.
//
// A damaged SECTION is not recoverable and never was -- the marker folds the
// same bad bytes -- so that case rejects with or without this code.
//
// It costs about 1 040 bytes: img_from_walk plus four scanners. On a part where
// that is 3 % of the flash it is cheap insurance; on one where it is 19 % of
// what you are short, it is a choice. Turning it off leaves the reject path,
// which is what a damaged section already takes: say so and run empty, and let
// the FAILSAFE ladder take over.
// ---------------------------------------------------------------------------
#if defined(CSP_ROM_RECOVER) && (CSP_ROM_RECOVER==1)

#define CSP_SECT_MAXWALK 16
#define CSP_SECT_NEEDED   7

static int img_from_walk(const uint8_t* base, img_p_t* p)
{
    uint32_t off = (uint32_t)sizeof(csp_image_header_t);
    int seen = 0;
    int i;

    memset(p, 0, sizeof(*p));
    for (i = 0; i < CSP_SECT_MAXWALK; i++) {
	csp_sect_t sc = ro_sect((const csp_sect_t*)(base + off));
	const uint8_t* data = base + off + sizeof(csp_sect_t);
	if (sc.len == 0 || sc.len > (uint32_t)MAX_INSTRS * sizeof(csp_instr_t))
	    break;                             // nonsense length: stop here
	if (csp_tag_is(sc.tag, CSP_SECT_DECL))    { p->str    = (const char*)data;        seen++; }
	else if (csp_tag_is(sc.tag, CSP_SECT_DECL))   { p->decl   = (const csp_decl_t*)data;  seen++; }
	else if (csp_tag_is(sc.tag, CSP_SECT_INSTR))  { p->instr  = (const csp_instr_t*)data; seen++; }
	else if (csp_tag_is(sc.tag, CSP_SECT_IDG))    { p->idg    = (const index_t*)data;     seen++; }
	else if (csp_tag_is(sc.tag, CSP_SECT_OFS))    { p->ofs    = (const index_t*)data;     seen++; }
	else if (csp_tag_is(sc.tag, CSP_SECT_EDG))    { p->edg    = (const index_t*)data;     seen++; }
	/* else: a section this build does not know -- step over it. A v9 image
	   still carries a 'STAT' section and lands in exactly this arm. */
	off += (uint32_t)sizeof(csp_sect_t) + sc.len;
	if (seen == CSP_SECT_NEEDED)
	    return 1;
    }
    return 0;
}

// True when firmware with executable rules is linked in (rom.c).
#endif /* CSP_ROM_RECOVER -- rom_verify/rom_graph_ok below are NOT optional */

int csp_has_firmware(void)
{
    const uint8_t* base = ro_ref(&rom_image).base;
    return ro_header((const csp_image_header_t*)base).n_instr > 0;
}

// Verify the image against its baked header, section by section. Returns 0 on
// success, or a rostring naming the corrupt section for the caller to print.
// Per-section so a flipped flash cell is PINPOINTED, not just "corrupt". The
// header itself is checked first (crc_hdr over every byte above it -- magic,
// size, role, generation, counts, section CRCs and the offsets), so neither a
// corrupt count nor a corrupt offset can mislead the section checks. Byte-CRC
// is valid because host and target are both little-endian and str/decl/instr/
// state are all byte-stable (see the CSP_STATIC_ASSERT at csp_crc16).
static rostring_t rom_verify(const img_p_t* p, const csp_image_header_t* h)
{
    if (csp_crc16(0xFFFF, h, sizeof(*h) - sizeof(uint16_t), 0) != h->crc_hdr)
	return ros_hdr;
    if (csp_crc16(0xFFFF, p->str, h->n_str, 1) != h->crc_str)
	return ros_str;
    if (csp_crc16(0xFFFF, p->decl, (size_t)h->n_decl * sizeof(csp_decl_t), 1)
	!= h->crc_decl)
	return ros_decl;
    if (csp_crc16(0xFFFF, p->instr, (size_t)h->n_instr * sizeof(csp_instr_t), 1)
	!= h->crc_instr)
	return ros_instr;
    // NOTE: the reactive graph is checked SEPARATELY (rom_graph_ok), not here --
    // a corrupt graph is recoverable (run sequential), a corrupt anything-else is
    // not. Keeping it out of rom_verify keeps this function "fatal sections only".
    return NULL;
}

// Verify the reactive-graph section on its own. Returns 1 if intact (or absent),
// 0 if corrupt. Separate from rom_verify because a bad graph is NOT fatal: the
// graph only tells the reactive scheduler which rules a change wakes -- pure
// optimization. If just it is corrupt the instructions and decls are still
// trustworthy, so csp_load_image drops the graph (rom_nedg = 0) and the program
// runs full sequential (csp_cycle -> csp_eval), which the transaction model
// guarantees yields the same committed state. Degrade toward running, not dead.
// The three arrays are folded in the same order and sizes the generator used:
// idg[n_decl], ofs[n_decl+1], edg[n_edg].
static int rom_graph_ok(const img_p_t* p, const csp_image_header_t* h)
{
    uint16_t crc;
    if (h->n_edg == 0)
	return 1;   // no graph: stub sections, never read -- nothing to verify
    crc = csp_crc16(0xFFFF, p->idg, (size_t)h->n_decl * sizeof(index_t), 1);
    crc = csp_crc16(crc, p->ofs, (size_t)(h->n_decl + 1) * sizeof(index_t), 1);
    crc = csp_crc16(crc, p->edg, (size_t)h->n_edg * sizeof(index_t), 1);
    return crc == h->crc_graph;
}

// --- header-corruption recovery: self-verifying section END markers ---------
// When crc_hdr fails, the header's counts, CRCs and OFFSETS are all suspect. The
// offsets are recovered by walking the prologues (img_from_walk); the counts and
// the integrity come from the sections themselves. decl and instr each end with
// a self-verifying marker (DECL_END_MARK / OP_END_MARK, see csp_dump_code) whose
// crc covers the section data + itself with the crc field zeroed, and str/state
// carry the same idea as a sentinel plus trailer. Scanning for the marker
// recovers the entry count (its position) AND confirms integrity, INDEPENDENT of
// the header. Each scan is bound by the array's compile-time max, so a missing
// or corrupt marker cannot read unboundedly.

#if defined(CSP_ROM_RECOVER) && (CSP_ROM_RECOVER==1)
// Recover the decl entry count via its END marker; -1 if not intact.
NOINLINE static int rom_scan_decl(const csp_decl_t* decl)
{
    int p;
    if (decl == NULL) return -1;
    // CSP_PROVISION_DECLS, not MAX_DECLS: the encoding ceiling is 32768 entries
    // now, and a header-less scan that walks that far past a corrupt marker reads
    // 256K of flash that no target has. The bound is "no image is bigger than
    // this", which is what MAX_DECLS happened to mean when the scan was written.
    for (p = 0; p <= CSP_PROVISION_DECLS; p++) {
	csp_decl_t m;

	ro_copy_decl(&decl[p], &m);
	if (csp_decl_get_type(&m) == DECL_END_MARK) {
	    // csp_decl_t m; ro_copy_decl(&decl[p], &m);
	    uint16_t stored = csp_decl_get_em_crc(&m), crc;
	    csp_decl_set_em_crc(&m, 0);                          // the crc field reads 0 in the fold
	    crc = csp_crc16(0xFFFF, decl, (size_t)p * sizeof(csp_decl_t), 1);
	    crc = csp_crc16(crc, &m, sizeof(m), 0);   // marker copy is in RAM
	    return (crc == stored) ? p : -1;
	}
    }
    return -1;
}

// Recover the instr entry count via its END marker; -1 if not intact.
NOINLINE static int rom_scan_instr(const csp_instr_t* instr)
{
    int p;
    if (instr == NULL) return -1;
    for (p = 0; p <= MAX_INSTRS; p++) {
	csp_instr_t m;

	ro_copy_instr(&instr[p], &m);
	if (csp_instr_get_op(&m) == OP_END_MARK) {
	    uint16_t stored = csp_instr_get_em_crc(&m), crc;
	    csp_instr_set_em_crc(&m, 0);
	    crc = csp_crc16(0xFFFF, instr, (size_t)p * sizeof(csp_instr_t), 1);
	    crc = csp_crc16(crc, &m, sizeof(m), 0);
	    return (crc == stored) ? p : -1;
	}
    }
    return -1;
}

// Recover the str byte count via its 0xFF sentinel trailer (0xFF is never a
// valid length byte or ASCII char), then verify the 2-byte CRC after it. -1 if
// not intact. Bound by the name-position range.
NOINLINE static int rom_scan_str(const char* str)
{
    int p;
    if (str == NULL) return -1;
    for (p = 0; p < (int)MAX_NAMEIDS; p++) {
	if ((uint8_t)ro_byte((const uint8_t*)&str[p]) == 0xFF) {
	    uint16_t stored = (uint8_t)ro_byte((const uint8_t*)&str[p+1]) |
			      ((uint16_t)(uint8_t)ro_byte((const uint8_t*)&str[p+2]) << 8);
	    return (csp_crc16(0xFFFF, str, p, 1) == stored) ? p : -1;
	}
    }
    return -1;
}

#endif /* CSP_ROM_RECOVER */

// Activate an image: run it in place from flash by setting the RAM base offsets
// to the image's sizes. No copy -- csp_get_decl/instr read flash for logical
// indices below the base. The parse_file DECL_END terminator at the end of the
// image is dropped so RAM decls append seamlessly.
//
// `base` is the first byte of the image object; everything else is reached by
// offset from it, so this is the same code for the linked rom, a FAILSAFE bank
// or a copy found by scanning flash.
// Load one image, or REFUSE it.
//
// Returns 0 when the image is installed and -1 when it is not. The distinction
// exists because a caller may have somewhere else to go: with images in flash
// slots, "this one is damaged" and "there is nothing to run" are different
// answers, and only the caller knows whether a second candidate exists.
//
// Nothing in st is touched until every check has passed -- see the commit point
// below -- so a refusal leaves the caller free to try another image on top of
// an untouched state.
NOINLINE int csp_load_image(csp_rt_t* st, const uint8_t* base)
{
    csp_image_header_t h = ro_header((const csp_image_header_t*)base);
    img_p_t p;
    rostring_t bad;
    index_t nd;

    if ((h.magic[0] != CSP_IMAGE_MAGIC0) || (h.magic[1] != CSP_IMAGE_MAGIC1) ||
	(h.magic[2] != CSP_IMAGE_MAGIC2) || (h.magic[3] != CSP_IMAGE_MAGIC3))
	return -1;                // not an image at all
    if (h.n_decl == 0)            // carries no program
	return -1;
    nd = h.n_decl;
    img_from_hdr(base, &h, &p);
    // Reject a stale or corrupt generate before touching ps.*: an incompatible
    // image would otherwise be read as garbage decls/instructions. Version
    // catches "generated by an older csp" (layout changed); the per-section CRC
    // catches a damaged flash image and names the section. Either way run EMPTY
    // (return before rom_* are set) with a message, so the board is usable and
    // the cause is visible instead of a silent crash.
    if (h.version != ROM_FORMAT_VERSION) {
	csp_print_lit(LOADTXT(11, "ROM rejected: format "));
	csp_print_uint(h.version);
	csp_print_lit(", firmware expects ");
	csp_print_uint(ROM_FORMAT_VERSION);
	csp_print_line(" -- regenerate the image");
	return -1;
    }
    // Same format, other numbers: a float constant written by a fixpoint build
    // reads as garbage on a float one, and the other way round.
    if (h.flags != CSP_IMG_FLAGS) {
	csp_print_lit(LOADTXT(16, "ROM rejected: image flags "));
	csp_print_uint(h.flags);
	csp_print_lit(", firmware expects ");
	csp_print_uint(CSP_IMG_FLAGS);
	csp_print_line(" -- regenerate the image");
	return -1;
    }
    if ((bad = rom_verify(&p, &h)) != NULL) {
	// Recover ONLY when the header itself (crc_hdr) is the casualty: then its
	// counts, CRCs and offsets are all suspect, but the sections may be whole.
	// Walk the prologues for the offsets, then let each section prove itself
	// through its own marker. A DATA corruption (a section CRC failing with
	// crc_hdr intact) is NOT recoverable -- the marker folds the same bad
	// bytes -- so those still reject.
	int rnd = -1, rnn = -1, rns = -1;
#if defined(CSP_ROM_RECOVER) && (CSP_ROM_RECOVER==1)
	if (bad == ros_hdr) {
	    img_p_t w;
	    if (img_from_walk(base, &w)) {
		p = w;
		rnd     = rom_scan_decl(p.decl);
		rnn     = rom_scan_instr(p.instr);
		rns     = rom_scan_str(p.str);
	    }
	}
#endif
	// With recovery off the three stay -1, so this is dead and the reject
	// below is the only outcome -- exactly what a damaged section gets.
	if ((rnd >= 0) && (rnn >= 0) && (rns >= 0)) {
	    // Every section self-verified via its own marker, and the prologues
	    // gave their positions -- fully independent of the rotten header.
	    // States need no recovery of their own: they are declarations, so
	    // rom_scan_decl covers them.
	    h.n_decl  = (uint16_t)rnd;
	    h.n_instr = (uint16_t)rnn;
	    h.n_str   = (uint16_t)rns;
	    h.n_edg   = 0;            // the graph has no marker: drop it, run seq
	    nd = h.n_decl;
	    csp_print_line(LOADTXT(12, "ROM header CRC bad -- sections verified by walk"));
	}
	else {
	    csp_print_lit(LOADTXT(13, "ROM rejected: CRC mismatch in "));
	    csp_print_rostr(bad);
	    csp_print_line(LOADTXT(14, " section (corrupt flash image)"));
	    return -1;
	}
    }
    // Committed as one descriptor, and only now -- everything above may still
    // reject the image, and a half-set st would leave the runtime pointing into
    // flash it has not verified.
    st->rom_p = p;
    // The decl cache is keyed by index alone, so it has to go when the array it
    // indexes changes. (memset in csp_rt_init handles the cold start.)
    memset(st->dcache_key, 0, sizeof(st->dcache_key));
    if (nd > 0) {
	csp_decl_t last_;

	ro_copy_decl(&p.decl[nd-1], &last_);

	if (csp_decl_get_type(&last_) == DECL_END)
	    nd--;                 // drop the trailing terminator
    }
    st->rom_nd   = nd;
    st->rom_nn   = h.n_instr;
    // An image has no flat string section any more: identifier text comes in
    // the image's INSTRUCTIONS, as OP_SEGMENT runs. rom_strp is set below,
    // once the segments have been found and measured.
    st->rom_nedg = h.n_edg;
    // A corrupt graph is recoverable where a corrupt section above is not: drop
    // the baked graph and let csp_cycle fall back to full sequential (rom_nedg
    // == 0 -> csp_eval). The program still runs -- reactive is just an
    // optimization -- so warn instead of rejecting. (See rom_graph_ok.)
    if (!rom_graph_ok(&p, &h)) {
	st->rom_nedg = 0;
	csp_print_line(LOADTXT(15, "ROM graph corrupt -- running sequential"));
    }
    // Rebase the parse state onto ROM: RAM starts empty above the ROM sizes.
    // This discards the RAM State/strings csp_rt_init created -- State is now
    // ROM decl 0, and the ROM string prefix mirrors init's so the states table
    // (INIT/NORMAL name offsets) still resolves correctly through the flash.
    st->ps.nd   = st->rom_nd;
    st->ps.nn   = st->rom_nn;
    // The image's names are in its segments. Derive how much is used from the
    // LAST one: every earlier segment is full, so the total is (nseg-1) whole
    // segments plus that one's high-water mark.
    csp_str_resize(st);
    // AND THAT IS THE ROM's TEXT, the floor every "back to the baseline" --
    // /clear, /undo, a failed EEPROM load -- resets ps.strp to (CSP_BASE_STRP).
    // It was left at 0, so the floor was what csp_rt_init had made before the
    // image came in (61 bytes on wintersbone_s3): a reset cut the image's text
    // there, csp_str_skip_fill stopped skipping segment tails beyond it, and
    // every unused byte at the end of a segment counted as an empty name.
    // Names after the first short segment shifted by that many -- six, the
    // board's /list showing PmuDcSet's record as "PmuVbat" (2026-10-14).
    st->rom_strp = st->ps.strp;
    csp_str_recount(st);              // count the ROM's strings into ps.nstr
    st->gsx = 0;                      // State is ROM decl 0
    if (st->cs)
	st->cs->sx = st->gsx;         // the parse cursor follows it
    // Nothing to restore: the program's states came back with its DECLARATIONS,
    // as DECL_STATES blocks, which the rebase above already pointed at. The
    // image's state section is empty (see csp_dump_code) and this loop used to
    // be the only thing that read it.
    return 0;
}

// --- the linked-image registry -----------------------------------------------
// csp -C emits a CSP_REGISTER_IMAGE for every image, so the linker collects
// their addresses into one array. This answers "what did this build link in",
// which is a different question from "what is on the chip" -- the latter needs a
// flash scan, and finds images nobody linked (a FAILSAFE flashed on its own, an
// A/B slot updated in the field). Same loader either way; only discovery
// differs.

#if defined(CSP_NO_IMAGE_REGISTRY)
// No section, so nothing to enumerate. csp_load_rom does not come through here
// -- it takes rom_image directly -- so the firmware still runs its own image.
static int linked_count(void) { return 0; }
static const uint8_t* linked_at(int i) { (void)i; return NULL; }
#else
static int linked_count(void)
{
    return (int)(__stop_csp_images - __start_csp_images);
}

static const uint8_t* linked_at(int i)
{
    if ((i < 0) || (i >= linked_count()))
	return NULL;
    return __start_csp_images[i];
}
#endif

// THE IMAGES ARE NUMBERED the linked ones first, then the application slots
// in the order the part's map lists them -- what /images prints, sys.Image
// reports and sys.Boot asks for. A slot is a number whether it holds an image
// or not, so writing one does not renumber the others; whoever reads it checks
// the magic (csp_find_image_skip does). A slot that holds a LINKED image --
// a part whose firmware places its program on slot A -- is that image and is
// not counted twice.
#if defined(CSP_HAVE_FLASH)
// The kth slot that is not a linked image, as memory; NULL past the last.
static const uint8_t* slot_at(int k, int* nslots)
{
    const csp_device_t* d = csp_device();
    int n = 0;
    uint8_t i;

    for (i = 0; (d != NULL) && (i < d->nregion); i++) {
	const csp_region_t* r = &d->region[i];
	const uint8_t* p;
	int j, linked = 0;
	if (r->kind != CSP_REG_APP)
	    continue;
	if ((p = csp_flash_map(csp_region_offset(d, r))) == NULL)
	    continue;
	for (j = 0; j < linked_count(); j++)
	    if (linked_at(j) == p)
		linked = 1;
	if (linked)
	    continue;
	if (n++ == k)
	    return p;
    }
    if (nslots != NULL)
	*nslots = n;
    return NULL;
}
#endif

int csp_image_count(void)
{
    int n = 0;
#if defined(CSP_HAVE_FLASH)
    (void)slot_at(-1, &n);
#endif
    return linked_count() + n;
}

// Does an image start here: the magic, nothing more (an empty slot reads 0xff).
int csp_image_is(const uint8_t* base)
{
    csp_image_header_t h;
    if (base == NULL)
	return 0;
    h = ro_header((const csp_image_header_t*)base);
    return (h.magic[0] == CSP_IMAGE_MAGIC0) && (h.magic[1] == CSP_IMAGE_MAGIC1) &&
	(h.magic[2] == CSP_IMAGE_MAGIC2) && (h.magic[3] == CSP_IMAGE_MAGIC3);
}

const uint8_t* csp_image_at(int i)
{
    if (i < linked_count())
	return linked_at(i);
#if defined(CSP_HAVE_FLASH)
    return slot_at(i - linked_count(), NULL);
#else
    return NULL;
#endif
}

// Pick the best linked image for a role: the highest generation whose header
// verifies. Header only -- the section CRCs are csp_load_image's business, and
// checking them twice would double the boot cost for no new information.
const uint8_t* csp_find_image(unsigned role)
{
    return csp_find_image_no(role, NULL);
}

// The same choice, with the registry INDEX it landed on -- the number /images
// prints, and what sys.Image reports so a node can say which of its images is
// actually running. -1 when nothing matched (the caller then falls back to the
// linked rom_image, which is not in the registry and has no index).
const uint8_t* csp_find_image_no(unsigned role, int* nop)
{
    return csp_find_image_skip(role, nop, 0);
}

// ...and the same, ignoring the images in `skip`.
//
// One bit per registry index. It is what lets csp_load_rom go ROUND again after
// an image is refused: rank on the header, discover the damage on load, take
// that one out of the running and rank what is left. Header CRC is all a rank
// can see -- the section CRCs are csp_load_image's business -- so the second
// look is the only way a bad section can lose.
//
// 32 candidates. Past that an image cannot be marked, so it would be offered
// forever; csp_load_rom bounds its loop for that reason and does not rely on
// this alone.
const uint8_t* csp_find_image_skip(unsigned role, int* nop, uint32_t skip)
{
    const uint8_t* best = NULL;
    unsigned best_gen = 0;
    int best_no = -1;
    int n = csp_image_count();
    int i;

    if (nop != NULL)
	*nop = -1;

    for (i = 0; i < n; i++) {
	const uint8_t* base = csp_image_at(i);
	csp_image_header_t h;
	if ((i < 32) && (skip & ((uint32_t)1 << i)))
	    continue;
	if (base == NULL)
	    continue;
	h = ro_header((const csp_image_header_t*)base);
	if ((h.magic[0] != CSP_IMAGE_MAGIC0) || (h.magic[1] != CSP_IMAGE_MAGIC1) ||
	    (h.magic[2] != CSP_IMAGE_MAGIC2) || (h.magic[3] != CSP_IMAGE_MAGIC3))
	    continue;
	if (h.role != role)
	    continue;
	if (csp_crc16(0xFFFF, &h, sizeof(h) - sizeof(uint16_t), 0) != h.crc_hdr)
	    continue;             // a rotten header cannot be ranked; skip it
	if ((best == NULL) || (h.generation >= best_gen)) {
	    best = base;
	    best_gen = h.generation;
	    best_no = i;
	}
    }
    if (nop != NULL)
	*nop = best_no;
    return best;
}

NOINLINE static void csp_load_rom_sys(csp_rt_t* st);

#if defined(CSP_IMAGE_OVERRIDE)
// The host only (--image=FILE): an image read from a file runs as the ROM, ahead
// of everything below -- a node's, so a patch compiled here is the one the node
// would have made of the same lines (./cs node patch for a node without a
// compiler). Its header is the node's, so is the fingerprint a patch carries.
const uint8_t* csp_image_override = NULL;
#endif

// The firmware's own image, by the name every backend already calls.
NOINLINE void csp_load_rom(csp_rt_t* st)
{
    // Ask the registry for the best ROM-role image, so linking a second one with
    // a higher generation takes precedence -- A/B without touching the build.
    // Falling back to rom_image directly is deliberate: if --gc-sections ever
    // does collect the registry on some toolchain, the board still boots with
    // the image it was built with instead of nothing at all.
    int no;
    const uint8_t* base = NULL;

    // The REQUEST first, when there is one. st->boot_want is read out of the
    // settings store before this runs (csp_eeprom_peek), because the choice has
    // to be made before the image is loaded and the store is the only thing
    // that survives a power cycle to carry it.
    //
    // A request for an image that is missing or whose header does not verify is
    // NOT an error and NOT fatal: it falls through to the automatic choice
    // below. That is the whole point of the two fields being separate -- the
    // node comes up on something, and sys.Boot != sys.Image says what happened.
#if defined(CSP_IMAGE_OVERRIDE)
    if (csp_image_override != NULL) {
	base = csp_image_override;
	no   = -1;
    }
    else
#endif
    if (st->boot_want != CSP_BOOT_AUTO) {
	const uint8_t* want = csp_image_at((int)st->boot_want);
	if (want != NULL) {
	    csp_image_header_t h = ro_header((const csp_image_header_t*)want);
	    if ((h.magic[0] == CSP_IMAGE_MAGIC0) &&
		(h.magic[1] == CSP_IMAGE_MAGIC1) &&
		(h.magic[2] == CSP_IMAGE_MAGIC2) &&
		(h.magic[3] == CSP_IMAGE_MAGIC3) &&
		(h.role == CSP_ROLE_ROM) &&
		(csp_crc16(0xFFFF, &h, sizeof(h) - sizeof(uint16_t), 0)
		 == h.crc_hdr)) {
		base = want;
		no   = (int)st->boot_want;
	    }
	}
    }
    // Try it, then keep trying.
    //
    // Ranking can only see the HEADER; the section CRCs are discovered when the
    // image is actually loaded. So an image can win the ranking and then turn
    // out to be damaged -- and for an image in a flash slot that is not a
    // curiosity, it is the case A/B exists for. Each refusal takes that
    // candidate out of the running and the next best is ranked from what is
    // left. csp_load_image touches nothing in st until it has committed, so
    // going round again is safe.
    //
    // Bounded by the registry size and not by the skip mask alone: past 32
    // images a candidate cannot be marked, and an unbounded loop would then
    // offer the same broken one forever.
    {
	uint32_t skip = 0;
	int rounds = csp_image_count() + 1;

	while (rounds-- > 0) {
	    if (base == NULL)
		base = csp_find_image_skip(CSP_ROLE_ROM, &no, skip);
	    if (base == NULL)
		break;
	    // Recorded, not written: sys.Image is a value SLOT and there are
	    // none until csp_rt_start has laid the tables out. It publishes
	    // this then. Set per attempt, so what is recorded is what RAN.
	    st->image_no = no;
	    // The identity of what is about to run, for the eeprom patch to be
	    // matched against. This is the only place that knows which image
	    // won -- see the field's note in csp.h.
	    st->rom_fp = ro_header((const csp_image_header_t*)base).crc_hdr;
	    if (csp_load_image(st, base) == 0) {
		csp_load_rom_sys(st);
		return;
	    }
	    if ((no >= 0) && (no < 32))
		skip |= (uint32_t)1 << no;
	    base = NULL;
	}
    }
    // Last resort: the image this firmware was BUILT with, whether or not the
    // registry knows about it. Deliberate -- if --gc-sections ever collects the
    // registry on some toolchain, the board still comes up with its own program
    // instead of with nothing at all.
    base = ro_ref(&rom_image).base;
    no   = -1;
    st->image_no = no;
    st->rom_fp = ro_header((const csp_image_header_t*)base).crc_hdr;
    csp_load_image(st, base);
    csp_load_rom_sys(st);
}

// The Sys handles, after an image has replaced every declaration.
//
// Split out because csp_load_rom now has two ways to finish -- a candidate that
// loaded, or the built-in fallback -- and this has to happen on both.
NOINLINE static void csp_load_rom_sys(csp_rt_t* st)
{
    // The image replaces every declaration, so the Sys handles csp_rt_init just
    // set describe THIS firmware's runtime region and not the one the image was
    // built against. They agree whenever both were built with a Sys -- it sits at
    // the same offset, right after State -- but an image from a firmware that had
    // none puts the PROGRAM's declarations there, and the listing would then hide
    // the first five lines of it. Confirm what is actually at those indices
    // rather than assume the two builds match.
    if ((st->sys_mod != BAD_INDEX) &&
	((INDEX(st->sys_mod) >= st->ps.nd) ||
	 (decl(st, INDEX(st->sys_mod), type) != DECL_MODULE) ||
	 !csp_str_eq_ro(st, decl_name_pos(st, st->sys_mod), ros_Sys, 3) ||
	 (INDEX(st->sys_obj) >= st->ps.nd) ||
	 (decl(st, INDEX(st->sys_obj), type) != DECL_OBJECT)))
	st->sys_mod = st->sys_obj = BAD_INDEX;
}

// Backend hook: hand out the raw RAM for the code arena. The memory source is a
// per-target choice; the layout below is shared. Default is a static buffer so a
// new backend (LPCopen, bare-metal, no-heap) works with no porting. A weak
// symbol would be cleaner but gets stripped under -ffunction-sections/gc-sections
// on some targets (see the weak-ROM note), so select at build time instead.
// `want` is how much the runtime would like to claim; *got is set to what the
// backend can actually hand over (a claim may cap out, a static buffer is fixed).
#if defined(CSP_ARENA_CUSTOM)
// backend provides its own csp_arena_mem() (e.g. sbrk-based claim of free RAM)
#elif defined(CSP_ARENA_MALLOC)
uint8_t* csp_arena_mem(size_t want, size_t* got)   // claim ONCE, then reuse
{
    // Allocated once and cached: the pool lives for the whole run, so a second
    // call (csp_rt_init re-runs on /load) must return the SAME block. malloc'ing
    // again would leak the first arena AND, on a RAM-tight target, shrink freeRam
    // so the recomputed `want` is smaller -- csp_rebuild then OOMs ("too many
    // declarations") even though the program fit at boot. The first claim (boot,
    // max freeRam) is the one to keep; later `want` values are ignored.
    static uint8_t* arena = NULL;
    static size_t   arena_size = 0;
    if (arena == NULL) {
	arena = (uint8_t*)malloc(want);
	arena_size = arena ? want : 0;
    }
    *got = arena_size;
    return arena;
}
#else
uint8_t* csp_arena_mem(size_t want, size_t* got)   // portable default: no heap
{
    static uint8_t arena[CSP_ARENA_BYTES] __attribute__((aligned(8)));
    *got = (want < sizeof(arena)) ? want : sizeof(arena);  // fixed ceiling
    return arena;
}
#endif

// Lay out the RAM code arena as two forward-indexed regions: instr[] (MAX_INSTRS
// +1 slots -- the last is the immediate-eval scratch slot) followed by decl[].
// `size` is reserved for a future single shared pool; step 1 uses the fixed
// layout that exactly matches the old static arrays. The raw memory comes from
// the csp_arena_mem() backend hook. Returns 0 on success, -1 on failure.
// Struct size the RAM model should charge. On a target it is the real thing; on
// the host --board overrides it with the target's (16/32-bit) size so the model
// is not skewed by the host's wider pointers.
size_t csp_sim_state = 0;
// Not static: cmd_memory in csp_repl.c reports it, and it was the ONLY tie the
// command layer had back into the runtime when the two were separated.
uint32_t model_state(void)
{
    return (uint32_t)(csp_sim_state ? csp_sim_state : sizeof(csp_rt_t));
}

int csp_mem_init(csp_rt_t* st, size_t size)
{
    size_t want;
    // How much to CLAIM. With no explicit budget, take everything the system left
    // us less the stack we still grow into -- csp_system_ram_avail() already
    // excludes the system (freeRam() on a target: what is free after the core and
    // every linked library took theirs), so nothing about the board's overhead is
    // guessed. This one pool holds the program AND its derived data, so it is
    // CandySpeak's whole RAM budget, fixed at boot from what is actually free
    // rather than a per-board constant. `size` (linux -m) overrides, for testing a
    // tighter budget than the machine really has.
    if (size > 0)
	want = size;
#if !defined(CSP_ARENA_CUSTOM) && !defined(CSP_ARENA_MALLOC)
    // A FIXED STATIC ARENA is already reserved. It is a `static uint8_t
    // arena[CSP_ARENA_BYTES]` in .bss, nothing else can ever have those bytes,
    // and no amount of care here gives them back -- so ask for all of it.
    //
    // Deriving the claim from free RAM is right for a backend that ALLOCATES
    // (malloc, sbrk): there the pool competes with the stack and with whatever
    // else may take memory later. With a static array it is not merely
    // unnecessary, it is backwards -- the array is counted in .bss, so it comes
    // off the free figure the claim is computed from, and every byte added to
    // CSP_CODE_BUDGET is a byte taken from the pool it was meant to grow.
    //
    // Measured on bridgezone: a 9216-byte arena handed out 1032 bytes. The
    // other eight kilobytes were reserved and never used, and /memory reported
    // them as `system` -- which reads as the runtime being large rather than
    // the pool being starved.
    //
    // The stack reserve is not lost with it. It exists to keep a GROWING pool
    // away from a growing stack; a static array in .bss cannot grow into
    // anything.
    else
	want = CSP_ARENA_BYTES;
#else
    else {
	uint32_t avail = csp_system_ram_avail();
	// Charge for the struct ONCE. On a board csp_system_ram_avail() is
	// freeRam(), measured from the end of .bss -- which is where `state`
	// already sits -- so subtracting model_state() again takes
	// sizeof(csp_rt_t) away from the program for nothing. On the host it is a
	// MODEL, capacity minus the board's system figure, with no .bss in it at
	// all; there the struct has to come off or the simulation is optimistic
	// by exactly its size.
#if defined(ARDUINO)
	uint32_t over  = CSP_RAM_RESERVE + CSP_STACK_RESERVE;
#else
	uint32_t over  = model_state() + CSP_RAM_RESERVE + CSP_STACK_RESERVE;
#endif
	want = (avail > over) ? (avail - over) : 0;
    }
#endif
    want = CSP_A8(want);

    // The backend hands back what it can actually give (a claim may cap out, a
    // static buffer is fixed). The whole block is the pool; CSP_CODE_BUDGET is no
    // longer the ceiling -- the claim is.
    st->mem = csp_arena_mem(want, &st->mem_size);
    if ((st->mem == NULL) || (st->mem_size < 16))
	return -1;
    st->mem_size &= ~(size_t)7;          // keep the decl anchor 8-aligned

    // The REPL line buffer, carved off the TOP of the pool before anything else
    // is laid out. NOT from csp_mid_alloc: a rebuild resets that allocator, and a
    // rebuild happens inside csp_process_line -- which is running out of this
    // very buffer, so it would be handed to something else mid-command. Taking it
    // off the top and lowering mem_limit makes it permanent for the life of the
    // arena, and both the decl anchor and the middle allocator stay below it
    // without needing to know it is there.
    {
	size_t want_line = st->mem_size / CSP_LINE_SHARE;
	if (want_line < CSP_LINE_MIN) want_line = CSP_LINE_MIN;
	if (want_line > CSP_LINE_MAX) want_line = CSP_LINE_MAX;
	want_line = CSP_A8(want_line);
	// A pool too small to hold both a line and a program is not a pool. Keep
	// the arena valid and let the caller's own size checks report it.
	if (st->mem_size <= want_line + 16)
	    return -1;
	st->mem_limit  = st->mem_size - want_line;
	st->line.buf   = (char*)st->mem + st->mem_limit;
	st->line.buf_size  = (uint16_t)want_line;

	// The history, below the line buffer and off the same top. Carved only
	// when the pool can spare it: a board that has to choose should spend
	// its bytes on the program, and the editor works without a history.
	//
	// Not at all under CSP_LINE_SIMPLE -- there is no editor to browse
	// with, and csp_line_t has no fields to point at it.
#if !defined(CSP_LINE_SIMPLE)
	{
	    size_t want_hist = st->mem_size / CSP_HIST_SHARE;

	    if (want_hist > CSP_HIST_MAX) want_hist = CSP_HIST_MAX;
	    want_hist = CSP_A8(want_hist);
	    if ((want_hist < CSP_HIST_MIN) ||
		(st->mem_limit <= want_hist + 64)) {
		st->line.hist = NULL;
		st->line.hist_size = 0;
	    }
	    else {
		st->mem_limit -= want_hist;
		st->line.hist = (char*)st->mem + st->mem_limit;
		st->line.hist_size = (uint16_t)want_hist;
	    }
	    st->line.hist_used = st->line.hist_at = 0;
	}
#endif
    }
    // Clear the POOL, not the whole block: /load re-runs csp_rt_init from inside
    // csp_process_line, which is reading the line out of the buffer above the
    // limit. Wiping it there pulled the command out from under its own handler.
    memset(st->mem, 0, st->mem_limit);
#ifdef CSP_STACK_WATCH
    // Top of the pool = the address the stack must never reach. mem_SIZE, not
    // mem_limit: the line buffer sits in the gap above the limit and the stack
    // must not reach that either.
    csp_arena_top = (char*)st->mem + st->mem_size;
#endif

    // Double-ended pool: instr[] grows up from the base, decl[] grows down from
    // the top of the CLAIMED block. ram_decl points at the topmost decl slot and
    // is indexed with a negated local index (ram_decl_at / csp_get_decl). Base and
    // top are both 8-aligned. They can never overlap: mem_fits keeps instr+decl,
    // and the middle bump allocator keeps the derived tables, inside mem_limit.
    st->ram_instr = (csp_instr_t*)st->mem;
    st->ram_decl  = (csp_decl_t*)(st->mem + st->mem_limit) - 1;
    // view/dset/buf/heap are all sized to the estimate in csp_rt_start.
    st->view = NULL;
    st->dset = NULL;
    st->eset = NULL;
    st->cset = NULL;
    st->view_cap = 0;
    st->heap[DIN] = st->heap[DOUT] = NULL;
    st->lheap = NULL;
    st->lheap_cap = 0;
    st->lwatch = NULL;
    st->buf = NULL;
    st->buf_cap = 0;
    st->heap_cap = 0;
    // input/output/timer are sized to the estimate in csp_rt_start too.
    st->offs = NULL;   st->object = NULL;    st->obj_cap = 0;
    st->module = NULL; st->mod_cap = 0;
    st->io = NULL;     st->io_obj = NULL;    st->io_cap = 0;
    st->timer = NULL;  st->timer_obj = NULL; st->timer_cap = 0;
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    // pending sets, rule_ip and idg/ofs/edg are all sized to actual in csp_csr.
    st->es.pending[0] = st->es.pending[1] = NULL;
    st->es.pending_cap = 0;
    st->es.obj_shift = 0;
    st->es.gen = 0;
    st->es.rule_ip = NULL;
    st->es.rule_state = NULL;
    st->es.n_rule = 0;
    st->es.idg = st->es.ofs = st->es.edg = NULL;
#endif
    return 0;
}

// Not the compiler's: csp_rt_init creates INIT and NORMAL before any program
// exists, so an exec-only build needs it too. It is a symbol-table operation
// that the parser also happens to call.
// How many states are declared so far. States live in DECL_STATES blocks of up
// to CSP_STATES_PER_DECL names each, filled front to back and never reordered,
// so counting the non-empty slots in declaration order gives both the total and
// -- since add_state only ever appends -- the number the next one gets.
//
// Derived rather than stored: ROM declarations come before RAM ones, a parse
// rollback rewinds the declaration count and takes the states with it, and
// nothing renumbers declarations. So the scan is the same answer every time,
// which is what lets the number a rule baked into OP_INSTATE stay valid.
#define state_count(st) csp_num_states(st)

// Not the compiler's: csp_rt_init creates INIT and NORMAL before any program
// exists, so an exec-only build needs it too. It is a symbol-table operation
// that the parser also happens to call.
//
// `blk` is the caller's cursor over the block being filled -- BAD_INDEX to open
// a new one. It is a LOCAL of the statement doing the adding, deliberately not
// state on csp_rt_t: packing forward inside one `#states` is safe because a
// rollback that rewinds the declaration count un-creates those blocks whole,
// while reaching back into a block an EARLIER line created would survive the
// rewind and leave the name behind.
// A fresh, empty states block. next_decl_index hands out the slot and nothing
// else -- csp_new_decl is what usually clears the record, and this path does
// not go through it because a states block has no name of its own.
NOINLINE index_t new_states_block(csp_rt_t* st)
{
    index_t ix;
    csp_decl_t* dp;

    if ((ix = next_decl_index(st)) == BAD_INDEX)
	return BAD_INDEX;
    dp = ram_decl_at(st, INDEX(ix));
    memset(dp, 0, sizeof(*dp));
    csp_decl_set_type(dp, DECL_STATES);
    return ix;
}

// THE NAME is a pointer and the string table takes RAM pointers, so interning
// stays here. Everything after it is indices and fields, and that half is a
// WORD -- csp_add_state_w in utils/words.terms, which answers the block the
// name landed in.
NOINLINE int add_state(csp_rt_t* st, const tstr_t* name, index_t* blk)
{
    int pos, s;
    index_t nb;

    if ((pos = lookup_string(st, name->ptr, name->len)) < 0) {
	if ((pos = new_string(st, name->ptr, name->len)) < 0)
	    return -1;
    }
    s = state_count(st);
    if ((nb = csp_add_state_w(st, (index_t)pos, *blk)) == BAD_INDEX)
	return -1;
    *blk = nb;
    DBG("added state %d\n", s);
    return s;
}
// The built-in Sys namespace: the node's own identity, in one place every
// program can name.
//
// Built HERE, by the runtime, for the same reason State is: an exec-only node
// has no parser, and a program that says `sys.Id` has to find the same field on
// a node that can compile and on one that cannot. Building it from source text
// would mean csp_rt.c calling csp_parse -- and that one reference is what stops
// --gc-sections from taking the whole compiler out of an exec-only image.
//
// NO INSTRUCTIONS. A module's OP_ENTER/OP_LEAVE pair exists to run its BODY, and
// the OP_NEW at an instantiation exists to point CURRENT at the instance before
// that body runs. A namespace has no body, so it needs none of the three:
// csp_rt_start walks DECL_OBJECT in declaration order, sizes offs[] from md.n
// and sets each member up without ever looking at md.ent. Five declarations,
// zero code.
//
// NO State either. A module normally gets one so that a state named inside it
// belongs to it; a namespace names no states. That is one whole leaf saved --
// see csp_parse_module's no_state, which is the same decision on the parser
// side.
//
// Fields, and who owns each. doc/IMAGES.md carries the Image/Boot half; the
// manual has no Sys section yet, and this comment used to claim it did.
//   Serial  #variable  the HARDWARE's. The platform publishes it at boot, so a
//                      stored setting must not win -- csp_setup runs after
//                      csp_settings_apply, which is exactly that order.
//   Id      #param     the OPERATOR's. A setting wins and survives a reflash.
//   Name    #param     likewise.
//   Image   #variable  STATUS: which image csp_load_rom actually booted.
//   Boot    #param     the REQUEST: which one to boot next time, or
//                      CSP_BOOT_AUTO for "highest generation".
// THE INTERNAL NAMES, by number. A word deals in cells and a rostring_t is a
// POINTER -- sixty-four bits on a host -- so a word cannot say "this name". It
// can say "name 3", and this is what 3 means.
//
// Seven entries, not the whole string table: a table over all three hundred
// would be 606 bytes of flash to give seven of them a number.
static rostring_t const sys_names[] RODATA = {
    ros_Sys, ros_Serial, ros_Id, ros_Name, ros_Image, ros_Boot, ros_sys
};

// One declaration of the Sys module, by name NUMBER. Everything csp_sys_module
// creates is a system declaration, so `sys` is not a parameter -- and the name
// has to be pulled into RAM either way (new_string memcpy's the text), which is
// what keeps this on the C side of the line.
NOINLINE index_t sysdecl(csp_rt_t* st, index_t name_id, index_t type)
{
    char b[12];
    tstr_t t;

    // SYSN_NONE is not an out-of-range name, it is NO name: the END marker
    // that closes the module has one, and giving it one costs four bytes of
    // string space that the #define test counts.
    if (name_id >= (index_t)(sizeof(sys_names) / sizeof(sys_names[0])))
	return csp_new_decl(st, NULL, (decl_t)type, 1);
    t.ptr = b;
    t.len = ro_strcpy(b, (rostring_t)ro_ptr(&sys_names[name_id]), sizeof(b));
    return csp_new_decl(st, &t, (decl_t)type, 1);
}

// csp_sys_module is a WORD now (utils/words.terms). Every statement in it but
// the seven names was a field store, and the names are numbers now -- see
// sys_names[] and sysdecl above.
#define csp_sys_module(st) csp_sys_module_w(st)

NOINLINE static ivalue_t get_md_n(csp_rt_t* st, index_t mx);

// Write what the runtime KNOWS into the Sys namespace, once the tables exist.
//
// After csp_settings_apply on purpose: these are facts about the machine, not
// preferences, so a stored setting must not be able to contradict them. It is
// the same ordering rule csp_setup follows for a hardware-owned field.
//
// By NAME, not by member ordinal. The members are declared in one place and
// read here; an ordinal would be a second copy of that order, and adding a
// field between two others would move it silently.
NOINLINE static void sys_publish(csp_rt_t* st)
{
    RO_TSTR(Image, ros_Image);
    index_t mx, base, ix;
    ivalue_t dn;
    value_t v;

    if ((st->sys_mod == BAD_INDEX) || (st->sys_obj == BAD_INDEX))
	return;
    mx   = st->sys_mod;
    base = (index_t)(INDEX(mx) + 1);
    dn   = get_md_n(st, mx);
    if ((ix = lookup_decl_in(st, &Image, base, base + dn)) == BAD_INDEX)
	return;
    v.u = (st->image_no < 0) ? 0 : (uvalue_t)st->image_no;
    {
	int cur_save = st->cur;
	index_t cbase_save = st->cbase;
	value_t* iptr;
	value_t* optr;
	csp_ctx_set(st, decl(st, INDEX(st->sys_obj), mq_m));
	if (csp_dio_slots(st, MAKE_INDEX(CURRENT, INDEX(ix)), &iptr, &optr) == 0)
	    *iptr = *optr = v;
	st->cur = cur_save;
	st->cbase = cbase_save;
    }
}

int csp_rt_init(csp_rt_t* st, int reactive, csp_cstate_t* cs)
{
    memset(st, 0x00, sizeof(csp_rt_t));
    st->cs = cs;   // NULL on a node that only runs images

    // Allocate the RAM code arena (instr[]/decl[]) before anything parses. The
    // line buffer comes off the top of it, so the line state can only be set up
    // afterwards -- and must be, because the memset above cleared need_prompt,
    // which used to be a global initialized to 1.
    if (csp_mem_init(st, 0) < 0)
	return -1;
    csp_line_init(&st->line);

    // The words from utils/words.terms. On a C build this does nothing; on a
    // bytecode build it installs the leaf hooks, and a word that runs before
    // it stops with MC_E_LEAF rather than reading a record through a null.
    csp_words_init(st);

    // The compiler's own tables, initialised on its side of the line. Dropping
    // this call is what lets --gc-sections take the whole compiler with it: the
    
    // ONLY the fields whose initial value is not zero. The memset above cleared
    // the whole struct, so nbuf, ps.nn/nd/nq/ns/line, ps.err (ERR_OK == 0),
    // ps.err_args, nt, nio, nm, cur, cs.nvar/rimp/n_sdef/rule_implicit,
    // list_nstate, ram_str[0] (an in-struct array), ufuncs, num_ufuncs and
    // uconst are already what they need to be.
    //
    // Writing them anyway was not free the way it looks: csp_mem_init and
    // csp_line_init sit between the memset and this point and both take `st`,
    // so gcc must assume they wrote anywhere in the struct. That kills what it
    // knew about the memset, and every redundant `= 0` came back as a real
    // 4-byte absolute store. Twenty-one of them, ~84 bytes of nothing.
    st->reactive = reactive;
    // 0, not 1. Byte 0 used to be reserved so that a name field of 0 could mean
    // "no name" -- but a HANDLE is what carries that now (handle 0 is the null
    // string), and the table can start where the storage does.
    st->ps.strp = 0;
    // Not zero: instruction index 0 is a valid place for a segment, so the
    // "not taken" marker has to be a value no index can be. The memset above
    // cleared this to 0, which would have read as "segment 0 is at 0".
    memset(st->str_seg, 0xFF, sizeof(st->str_seg));
    st->nseg = 0;
    st->ps.err_strp = CSP_ERR_STR_BYTES;
    if (st->cs) {
	st->cs->mdef = BAD_INDEX;  // no module being defined
	st->cs->sdef = -1;
	st->cs->blk_depth = 0;
	// dedicated scratch for the variable list during a <- parse
	st->cs->var = st->cs->var_buf;
    }
    st->sys_mod = st->sys_obj = BAD_INDEX;
    st->image_no = -1;    // until csp_load_rom picks one
    st->rom_fp   = 0;
    st->boot_want = CSP_BOOT_AUTO;   // until csp_sys_module runs; the
					     // memset above would leave 0, and
					     // decl 0 is State, a real index
    st->n_rule_emit = 1;   // the implicit rule body at the RAM range base
    {
	RO_TSTR(State, ros_State);
	RO_TSTR(INIT, ros_INIT);
	RO_TSTR(NORMAL, ros_NORMAL);
	RO_TSTR(FAILSAFE, ros_FAILSAFE);
	st->gsx = csp_new_decl(st,&State,DECL_VARIABLE,1);
	if (st->cs)
	    st->cs->sx = st->gsx;
	// Reserved states in fixed order: INIT=0, NORMAL=1, FAILSAFE=2 (sticky
	// safe state). User states follow from 3. The numbers are contract --
	// STATE_* in csp.h and the sticky check depend on them. One cursor for
	// all three, so they share a single block.
	{
	    index_t blk = BAD_INDEX;
	    if (add_state(st, &INIT, &blk) != STATE_INIT) {
		DBG("unable to add INIT state\n");
		return -1;
	    }
	    if (add_state(st, &NORMAL, &blk) != STATE_NORMAL) {
		DBG("unable to add NORMAL state\n");
		return -1;
	    }
	    if (add_state(st, &FAILSAFE, &blk) != STATE_FAILSAFE) {
		DBG("unable to add FAILSAFE state\n");
		return -1;
	    }
	}
#if !defined(CSP_NO_SYS_MODULE)
	if (csp_sys_module(st) < 0)
	    return -1;
#endif
	// The runtime/program boundary -- see csp_rt_t. States need no separate
	// one any more: they are declarations, so sys_nd covers them too --
	// and so is the Sys namespace above, which is why /clear cannot drop it.
	st->sys_nd   = st->ps.nd;
	st->sys_nn   = st->ps.nn;
	st->sys_strp = st->ps.strp;
    }
    st->list_state = -1;         // no #in block being listed
    return 0;
}

// Set user function table (called before parsing)
// rom = 1 if the funcs table (and, per-entry FUNC_RONAME, its names) is in ROM.
void csp_set_ufuncs(csp_rt_t* st, const csp_func_t* funcs, uint8_t count, uint8_t rom)
{
    st->ufuncs = funcs;
    st->num_ufuncs = count;
    st->ufuncs_rom = rom;
}

void csp_set_uconst(csp_rt_t* st, csp_const_fn uconst)
{
    st->uconst = uconst;
}

// The three setup_* below differed only in which values routine ran: load the
// declaration, find the view, and fill BOTH slots -- the committed one and the
// shadow -- from it. Written out three times that was three copies of the same
// six lines; here it is one, and each caller is a line.
static NOINLINE void setup_dio(csp_rt_t* st, index_t ix,
			       void (*fill)(value_t*, const csp_decl_t*))
{
    csp_decl_t d;
    csp_view_t* v;

    csp_load_decl(st, INDEX(ix), &d);
    v = csp_view(st, ix);
    fill(csp_slot(st, v, DOUT), &d);
    fill(csp_slot(st, v, DIN), &d);
}

// Takes the DECLARATION, not the arm: an arm is a view of csp_decl_t's union,
// and the union is what utils/layout.terms is replacing. Reading through the
// generated accessors here means this function does not have to change again
// when the layout becomes ours.
// A RUN OF SETTERS GOES THROUGH A LOCAL. Each setter is a read-modify-write of
// the slot, and a write through a pointer stops gcc keeping the bytes in
// registers -- so four of them in a row are four loads and four stores of the
// same word. Copied in, changed, copied back: one load, one store, and the
// middle is register work. Same reason as the ram_decl_at runs in
// doc/AVR_CODE_SIZE.md, and the copy is what keeps the fields this does NOT
// name (a digital .val that setup is not entitled to clear) exactly as they
// were.
static NOINLINE void setup_timer_values(value_t* ptr, const csp_decl_t* d)
{
    value_t v = *ptr;

    value_set_t_fired(&v,   0);
    value_set_t_val(&v,     csp_decl_get_tm_init(d));
    value_set_t_running(&v, csp_decl_get_tm_init(d));
    value_set_t_period(&v,  csp_decl_get_tm_period(d));
    *ptr = v;
}

// copy config data to value slot config
NOINLINE void setup_timer(csp_rt_t* st, index_t ix)
{
    setup_dio(st, ix, setup_timer_values);
}

static NOINLINE void setup_analog_values(value_t* ptr, const csp_decl_t* d)
{
    value_t v = *ptr;

    value_set_a_dir(&v, csp_decl_get_dir(d));
    value_set_a_pin(&v, csp_decl_get_an_pin(d));
    value_set_a_port(&v, csp_decl_get_an_port(d));
    value_set_a_pwm(&v, csp_decl_get_an_pwm(d));
    // No endian: it stays in the declaration, where .endian reads it from.
    // csp_setup applies this configuration itself, so nothing is pending.    
    value_set_a_cfg(&v, 0);
    *ptr = v;
}

// copy config data to value slot config
NOINLINE void setup_analog(csp_rt_t* st, index_t ix)
{
    setup_dio(st, ix, setup_analog_values);
}

static void NOINLINE setup_digital_values(value_t* ptr, const csp_decl_t* d)
{
    value_t v = *ptr;

    value_set_d_dir(&v, csp_decl_get_dir(d));
    value_set_d_pin(&v, csp_decl_get_di_pin(d));
    value_set_d_port(&v, csp_decl_get_di_port(d));
    value_set_d_pullup(&v, csp_decl_get_di_pullup(d));
    value_set_d_pulldown(&v, csp_decl_get_di_pulldown(d));
    value_set_d_invert(&v, csp_decl_get_di_invert(d));
    // A pulled-up input reads 1 until something pulls it down. On a board the
    // first input sweep says so anyway; on the host nothing ever reads a pin,
    // and every button to ground read pressed from the start -- no edge came.
    // Inverted, the level high is the value 0.
    if ((csp_decl_get_dir(d) == DIR_IN) && csp_decl_get_di_pullup(d))
	value_set_d_val(&v, !csp_decl_get_di_invert(d));
    // csp_setup applies this configuration itself, so nothing is pending. Left
    // set, it would spend a pinMode on the first cycle saying what setup just
    // said -- and on a slot that was never zeroed it would be whatever was
    // there before.    
    value_set_d_cfg(&v, 0);
    *ptr = v;
}

// copy config data to value slot config
NOINLINE void setup_digital(csp_rt_t* st, index_t ix)
{
    setup_dio(st, ix, setup_digital_values);
}

NOINLINE static index_t csp_buf_alloc(csp_rt_t* st, uint16_t nbytes,
				      uint8_t transport, uint32_t xref,
				      pindir_t dir);
NOINLINE static int parent_leaf(csp_rt_t* st, index_t ix);

// A bit view into someone else's buffer. Three callers fill exactly these seven
// fields from exactly the same places -- setup_field, setup_variable's bound
// branch, and the DECL_VIEW arm of csp_rt_start -- so the writes live here once,
// the same way setup_digital_values holds the digital slot fill.
//
// `ca` comes in BY VALUE, like the config arms do: it is four bytes, it arrives
// in registers, and it means the caller's whole csp_decl_t does not have to stay
// alive across the call.
// NOT through a local, unlike setup_digital_values. Measured on uno_bare: a
// csp_view_t is six bytes and every field is written, so the two memcpys cost
// 30 bytes MORE than seven read-modify-writes in place. The local pays only
// where the record is narrow enough to sit in registers.
static void setup_view_values(csp_view_t* vw, vtype_t vt, index_t buf,
			      const csp_decl_t* d)
{
    csp_view_set_kind(vw, VIEW_HEAP);
    csp_view_set_vt(vw, vt);
    csp_view_set_buf(vw,buf);
    csp_view_set_pos(vw,csp_decl_get_ca_bit(d));
    csp_view_set_len(vw,csp_decl_get_ca_len(d));      // already len-1
    csp_view_set_endian(vw, csp_decl_get_ca_endian(d));
    csp_view_set_flags(vw, 0);           // sub-view -> generic bit path
}

// Bind a #field to its frame. ca.id is the #buffer decl; that buffer was
// already allocated by setup_buffer (it has a lower decl index, since the frame
// must be declared before a field can view it), so this is purely a view.
NOINLINE int setup_field(csp_rt_t* st, index_t ix)
{
    csp_decl_t d; // csp_load_decl(st, INDEX(ix), &d);  // read ONCE -- see setup_buffer
    csp_decl_t dt;
    uint16_t pos; // = csp_decl_get_ca_bit(&d);                     // ca.bit is 9 bits: 0..511
    csp_view_t* pv = &st->view[parent_leaf(st, ix)];
    csp_view_t* vw;

    csp_load_decl(st, INDEX(ix), &d);
    pos = csp_decl_get_ca_bit(&d);

    // ca.bit is 9 bits and csp_view_t.pos is 16, so every bit of a 64-byte FD
    // frame (0..511) is addressable. The frame itself is the only bound.
    // csp_decl_get_ca_id(&d) is the #buffer this field views, a DIFFERENT decl.
    csp_load_decl(st, INDEX(csp_decl_get_ca_id(&d)), &dt);    
//    if (pos + csp_decl_get_ca_len(&d) + 1 > decl(st, csp_decl_get_ca_id(&d), bf_nbytes)*8) {
    if (pos + csp_decl_get_ca_len(&d) + 1 > csp_decl_get_bf_nbytes(&dt)*8) {
	csp_set_error(st, ERR_SYNTAX);          // field reaches past the frame
	return -1;
    }
    vw = &st->view[st_index(st, ix)];
    // shares the frame's buffer
    setup_view_values(vw, csp_decl_get_vt(&d), csp_view_get_buf(pv), &d); 
    return 0;
}

// ============================================================
// CAN frame I/O
//
// A frame is one buffer; its fields are bit views into it. So receiving is a
// memcpy into the committed (DIN) heap and sending is a memcpy out of it --
// the packing and unpacking is the view machinery, already there.
//
// This is where the CANopen PDO shapes fall out, without any PDO code:
//   RPDO       frame arrives -> fields change -> dependent rules enqueue
//   TPDO event a rule writes a field -> commit marks dirty -> sent
//   TPDO cyclic  Frame.X = ... ? timeout(T)  -- the timer is the trigger
// ============================================================

// ANYTHING that arrives in a buffer has to enter through the same door as any
// other device input: compare against the committed value, and where a field
// differs mark it dirty and push its dependents. That is what makes changed()
// see it and what wakes the reactive rules.
//
// Named for CAN until 2026-09-09, which it stopped being long before that: a
// datagram, a TCP segment, a chunk off the console wire and a route all come
// through here. The name said "frame" and every caller but one meant "bytes".
//
// No extra copy of the old bytes is needed -- the transaction already keeps
// one. The caller drops the new bytes into the DOUT shadow, DIN still holds the
// previous ones, so the diff below is old-vs-new, and commit then moves DOUT
// to DIN exactly as it does for a value a rule wrote.
NOINLINE static void buf_mark_fields(csp_rt_t* st, index_t b)
{
    int i;
    index_t own = csp_buf_get_owner(&st->buf[b]);
    // The frame's own leaf first. A frame declared as a plain #buffer (no #field
    // at all -- read with >>= or with bound variables) has nothing in
    // the input list, so without this nothing would be marked, commit would
    // copy nothing, and the received bytes would never reach the committed
    // half. heap_dset_copy moves the WHOLE buffer for any dirty leaf of it, so
    // this one mark is what actually lands the frame.
    //
    // Read off the buffer, not searched for: see csp_buf_t.owner.
    if (own != BAD_INDEX) {
	// Marked unconditionally, not diffed: a frame is wider than a value_t,
	// so there is no single value to compare. Granularity comes from the
	// per-field pass below; this mark only has to make the copy happen.
	bitset_set(st->dset, st_index(st, own));
	st->es.anyd = CSP_TRUE;
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
	if (st->reactive)
	    csp_enq_elist(st, own);
#endif
    }
    // Then per-field, so changed() has real granularity and only the fields
    // that moved wake their rules.
    for (i = 0; i < st->nio; i++) {
	index_t ix = csp_io_at(st, i);
	int leaf = st_index(st, ix);
	csp_view_t* vw = &st->view[leaf];
	// The VIEW answers this, not the declaration. io[] holds exactly three
	// kinds of leaf -- digital, analog and #field -- and the first two are
	// value slots (setup_slot) while a field is a bit view into its frame
	// (setup_field). So VIEW_HEAP identifies a field here, and the buffer id
	// then says whether it is a field of THIS frame.
	//
	// It used to ask decl(st, INDEX(ix), type), which is a csp_get_decl --
	// a flash copy of the whole declaration -- run for every entry in the I/O
	// list, on every received CAN frame. Two bytes of RAM answer the same
	// question, and the cheap test now comes first.
	if ((csp_view_get_kind(vw) != VIEW_HEAP) ||
	    (csp_view_get_buf(vw) != b))
	    continue;
	if (csp_heap_get(st, vw, DOUT).u == csp_heap_get(st, vw, DIN).u)
	    continue;  // this field of the frame is unchanged
	bitset_set(st->dset, leaf);
	st->es.anyd = CSP_TRUE;
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
	if (st->reactive)
	    csp_enq_elist(st, ix);
#endif
	st->es.update++;
    }
    csp_ctx_reset(st);
}

// Does this program listen to the bus? A driver loop has to keep running for a
// program whose only input is CAN -- there is no timer and nothing changes, so
// every other "is there work left" test says no and the loop would quit before
// the first frame ever arrived.
int csp_io_active(csp_rt_t* st)
{
    index_t b;
    // ANY inbound transport, not just CAN. The question this answers is "must
    // the loop keep running with no timers and nothing changing", and a
    // datagram or a sensor read is as good a reason as a frame.
    for (b = 0; b < st->nbuf; b++) {
	csp_buf_t* bp = &st->buf[b];
	if ((csp_buf_get_transport(bp) != TR_NONE) &&
	    (csp_buf_get_dir(bp) & DIR_IN))
	    return 1;
    }
    return 0;
}

// Drain the receive side. One frame can feed several buffers only if the same
// id is declared twice, so the loop below keeps scanning rather than stopping
// at the first match.
// Land `n` bytes into a buffer's shadow and mark what changed. Shared by every
// inbound transport: the arrival mechanism differs, what happens to the bytes
// afterwards does not.
// EXPORTED, because a port is the other caller. csp_webots.c has sensors that
// arrive as frames and no transport to carry them -- the Webots API is the
// mechanism -- and without this it would have to re-implement the shadow write,
// the dlc, the RXPEND flag and buf_mark_fields, which is four chances to get
// the commit wrong in a file that should only know about gyros.
NOINLINE void csp_buf_deliver(csp_rt_t* st, index_t b, const uint8_t* data,
			      uint16_t n)
{
    csp_buf_t* bp = &st->buf[b];
    uint16_t nb;
    nb = csp_buf_get_nbytes(bp);
    if (n > nb)
	n = nb;
    // Into the SHADOW, not the committed half: DIN must keep the previous
    // contents so buf_mark_fields can tell what actually changed.
    memcpy(st->heap[DOUT] + csp_buf_get_hp(bp), data, n);
    // published at commit
    csp_buf_set_dlc_in(bp, (uint8_t)((n > 255) ? 255 : n));
    // csp_commit turns this into BUF_F_RX
    csp_buf_or_flags(st, b, BUF_F_RXPEND);
    buf_mark_fields(st, b);
}

void csp_can_input(csp_rt_t* st)
{
    uint8_t data[64];
    uint32_t id;
    uint8_t len;
    int guard;

    // Bounded: a busy bus would otherwise keep this loop fed forever and the
    // cycle would never run.
    for (guard = 0; guard < CSP_CAN_RX_BURST; guard++) {
	index_t b;
	if (csp_can_recv(st, &id, data, &len) != 1)
	    return;
	for (b = 0; b < st->nbuf; b++) {
	    csp_buf_t* bp = &st->buf[b];
	    uint8_t n, nb;
	    if ((csp_buf_get_transport(bp) != TR_CAN) ||
		(csp_buf_get_xref(bp) != id) ||
		!(csp_buf_get_dir(bp) & DIR_IN))
		continue;
	    // Into the SHADOW, not the committed half: DIN must keep the previous
	    // frame so buf_mark_fields can tell what actually changed.
	    // A short frame updates only the bytes it carried. Clamp per buffer,
	    // not once: the same id may feed several buffers of different sizes.
	    nb = csp_buf_get_nbytes(bp);
	    n = (len < nb) ? len : nb;
	    memcpy(st->heap[DOUT] + csp_buf_get_hp(bp), data, n);
	    // what the sender actually sent
	    csp_buf_set_dlc_in(bp, n);
	    // csp_commit turns this into BUF_F_RX
	    csp_buf_or_flags(st, b, BUF_F_RXPEND);
	    buf_mark_fields(st, b);
	}
    }
}

// Send every out frame that either changed or was explicitly asked for.
// BUF_F_TX is what makes a CYCLIC PDO expressible: an unchanged frame is not
// dirty, so `F.tx = 1 ? timeout(T)` is the only way to say "send it anyway".
void csp_can_output(csp_rt_t* st)
{
    index_t b;
    for (b = 0; b < st->nbuf; b++) {
	csp_buf_t* bp = &st->buf[b];
	if ((csp_buf_get_transport(bp) != TR_CAN) ||
	    !(csp_buf_get_flags(bp) & (BUF_F_DIRTY|BUF_F_TX)))
	    continue;
	csp_buf_and_flags(st, b, ~(BUF_F_DIRTY|BUF_F_TX));
	if (csp_buf_get_dir(bp) & DIR_OUT)
	    csp_can_send(st, csp_buf_get_xref(bp), buf_heap_din_ptr(st,bp),
			 csp_buf_get_dlc(bp));
    }
}

// --- the other three transports ---------------------------------------------

// Defined with the routes below; the input pass collects through it.
static int sync_done(csp_rt_t* st, csp_buf_t* bp, uint16_t* n);

// UDP in, and the SYNCHRONOUS collections. Called from a port's csp_input,
// after csp_can_input.
//
// Ordering inside: collect finished transfers FIRST, then poll for datagrams.
// A transfer started last cycle is older data than a datagram that arrived
// since, and delivering the older one second would make the newer look stale
// for a cycle.
void csp_buf_input(csp_rt_t* st)
{
    index_t b;
    uint8_t con = 0;                   // which console ends a buffer is on

    // ONE pass. A buffer has exactly one transport, so the cases below are
    // disjoint per buffer and nothing here reads what another arm wrote -- two
    // passes bought an ordering between DIFFERENT buffers, which is an ordering
    // nothing can observe.
    for (b = 0; b < st->nbuf; b++) {
	csp_buf_t* bp = &st->buf[b];

	// THE CONSOLE WIRE MASK IS COUNTED FOR EVERY BUFFER, routed or not.
	// It arms the print tap, and a routed `in repl` buffer is exactly the
	// one that needs it -- skipping it below left the tap disarmed, so a
	// node whose output was routed captured nothing at all.
	if (TR_IS_CON(csp_buf_get_transport(bp)) &&
	    (csp_buf_get_dir(bp) & DIR_IN))
	    con |= (uint8_t)(1 << ((csp_buf_get_transport(bp) == TR_CONSOLE) ? CON_KEYS
								: CON_OUT));

	// The modem's own clock -- polling it, and closing a message that has
	// gone quiet -- runs every cycle whoever drains the buffer.
	if (csp_buf_get_transport(bp) == TR_SMS)
	    csp_sms_tick(st, csp_buf_get_xref(bp));

	// A ROUTE SOURCE belongs to its route, which drains it in the output
	// pass. Two owners would mean the chunk taken here is never sent.
	if (csp_buf_get_flags(bp) & BUF_F_ROUTED)
	    continue;

	if (TR_IS_SYNC(csp_buf_get_transport(bp))) {
	    uint16_t n;
	    int r;

	    // Collect a transfer csp_buf_output started, at the earliest, last
	    // cycle. Nothing to collect is the common case.
	    if (!(csp_buf_get_flags(bp) & BUF_F_BUSY))
		continue;
	    n = csp_buf_get_nbytes(bp);
	    r = sync_done(st, bp, &n);
	    if (r == 0)
		continue;              // still in flight; look again next cycle
	    csp_buf_and_flags(st, b, ~BUF_F_BUSY);
	    // A FAILED transfer is not a delivery. Leaving BUF_F_RXPEND clear
	    // is what makes `? Imu.rx` false on a bus error, so a rule guarded
	    // on it keeps the previous reading instead of acting on a
	    // half-written one.
	    if ((r > 0) && (csp_buf_get_dir(bp) & DIR_IN))
		csp_buf_deliver(st, b, buf_heap_dout_ptr(st, bp), n);
	}
	else if ((csp_buf_get_transport(bp) == TR_UDP) && (csp_buf_get_dir(bp) & DIR_IN)) {
	    index_t p, first = b;
	    uint16_t last = 0;
	    int guard, got = 0;

	    // TWO VIEWS OF ONE PORT, not two consumers of it. A port is bound
	    // ONCE and every `in udp <port>` buffer parses the SAME datagram --
	    // otherwise the second buffer takes whichever datagrams the first
	    // happened not to grab, which is not a shape anybody can write a
	    // program against. So the FIRST such buffer reads the port and hands
	    // the rest what it read (below); a later one does nothing here.
	    //
	    // Which also means the SENDER FILTER belongs to the port, not to the
	    // view: the address on the first buffer is the one that applies, and
	    // a different one on a second view is not a second filter. Two views
	    // of one port with two different peers is a contradiction, not a
	    // feature.
	    for (p = 0; p < b; p++) {
		csp_buf_t* op = &st->buf[p];
		if ((csp_buf_get_transport(op) == TR_UDP) &&
		    (csp_buf_get_dir(op) & DIR_IN) &&
		    (csp_buf_get_port(op) == csp_buf_get_port(bp))) {
		    first = p;
		    break;
		}
	    }
	    if (first != b)
		continue;

	    // STRAIGHT INTO THE BUFFER'S OWN SHADOW -- no staging array. A
	    // 1472-byte static (an Ethernet MTU) is a sensible size for a
	    // datagram and an absurd one for a runtime that runs on parts with
	    // 2K of RAM: it would cost every board those bytes whether or not
	    // the program had a single UDP buffer. Reading into the destination
	    // costs nothing and truncates a too-long datagram, which is what
	    // recv does anyway and what the declared size means.
	    //
	    // DRAIN THE PORT AND KEEP THE LAST -- everything ahead of it is
	    // DROPPED, deliberately.
	    //
	    // A datagram is a snapshot of the sender at the moment it left, and
	    // this buffer holds exactly one. Carrying the unread ones over to
	    // the next cycle hands the program a value that was already stale
	    // when we chose not to read it, and a peer faster than the cycle
	    // builds a backlog that never drains: the program then runs
	    // permanently behind reality, further behind the longer it runs,
	    // reading datagrams it can never catch up with. Dropping is what
	    // keeps `Rx.rx` meaning "the newest thing the peer said".
	    //
	    // This is a UDP judgement and does not generalise. A TCP or UART
	    // stream has no message boundaries to drop on, and leaving bytes in
	    // the kernel is the back-pressure that makes it a stream at all --
	    // whenever those grow a transport here they keep what they cannot
	    // take.
	    //
	    // Still bounded, the same reason csp_can_input is bounded: a flood
	    // must not own the cycle. The bound is on READS, and only the last
	    // one is unpacked -- the burst before it costs a recv each and no
	    // field marking, since nothing can observe a value the same input
	    // phase overwrites.
	    //
	    // THE SENDER FILTER goes down with the read. An `in` buffer's
	    // declared address is an accept test, not a destination -- 0.0.0.0,
	    // which is also what "no address" compiles to, takes anyone;
	    // anything else takes that peer alone. It is applied before the
	    // bytes land, so a datagram from elsewhere cannot overwrite the last
	    // good one; see the hook's comment in csp.h.
	    for (guard = 0; guard < CSP_UDP_RX_BURST; guard++) {
		uint16_t n = csp_buf_get_nbytes(bp);
		uint16_t nb;
		int r = csp_udp_recv(st, csp_buf_get_port(bp),
				     csp_buf_get_xref(bp),
				     buf_heap_dout_ptr(st, bp), &n);
		if (r < 0) // the port was refused: /state
		    csp_buf_or_flags(st, b, BUF_F_DEAD);
		if (r != 1)
		    break;
		nb = csp_buf_get_nbytes(bp);
		last = (n > nb) ? nb : n;
		got = 1;
	    }
	    if (got) {
		csp_buf_set_dlc_in(bp, (uint8_t)((last > 255) ? 255 : last));
		csp_buf_or_flags(st, b, BUF_F_RXPEND);
		buf_mark_fields(st, b);
		// And the other views of this port, with the LENGTH rather than
		// dlc: dlc saturates at 255 and a datagram may be longer.
		for (p = b + 1; p < st->nbuf; p++) {
		    csp_buf_t* op = &st->buf[p];
		    if ((csp_buf_get_transport(op) == TR_UDP) &&
			(csp_buf_get_dir(op) & DIR_IN) &&
			(csp_buf_get_port(op) == csp_buf_get_port(bp)))
			csp_buf_deliver(st, p, buf_heap_dout_ptr(st,bp), last);
		}
	    }
	}
	else if (((csp_buf_get_transport(bp) == TR_UART) ||
		  (csp_buf_get_transport(bp) == TR_SMS)) &&
		 (csp_buf_get_dir(bp) & DIR_IN)) {
	    // A wire, not a connection: it is either carrying bytes or quiet,
	    // and there is no third answer. Same stream discipline as TCP --
	    // take what arrived, leave the rest. A modem is the same shape: a
	    // message arrives as its text and a newline.
	    uint16_t n = csp_buf_get_nbytes(bp);
	    int got = (csp_buf_get_transport(bp) == TR_UART)
		? csp_uart_recv(st, csp_buf_get_xref(bp),
				buf_heap_dout_ptr(st, bp), &n)
		: csp_sms_recv(st, csp_buf_get_xref(bp),
			       buf_heap_dout_ptr(st, bp), &n);
	    if (got == 1) {
		csp_buf_set_dlc_in(bp, (uint8_t)((n > 255) ? 255 : n));
		csp_buf_or_flags(st, b, BUF_F_RXPEND);
		buf_mark_fields(st, b);
	    }
	}
	else if (csp_buf_get_transport(bp) == TR_TCP) {
	    uint16_t n = csp_buf_get_nbytes(bp);

	    // AN OUT BUFFER DIALS FROM THE FIRST CYCLE. A zero-length send means
	    // "make sure the connection is up" and writes nothing -- without it
	    // the socket was opened by the first byte anyone sent, the dial had
	    // not completed by the time it was written, and that byte was lost.
	    // It showed as `sys.Serial` reaching the far end as `Serial`: a
	    // whole chunk, gone, on every fresh connection.
	    if (csp_buf_get_dir(bp) & DIR_OUT)
		(void)csp_tcp_send(st, csp_buf_get_xref(bp), csp_buf_get_port(bp), NULL, 0);
	    if (!(csp_buf_get_dir(bp) & DIR_IN))
		continue;
	    // A STREAM: take what has arrived, up to the buffer, and leave the
	    // rest for the next cycle. No drain loop and no keep-the-last -- a
	    // byte has no newer version of itself, so nothing here may be thrown
	    // away the way a datagram is. One read per cycle is also what makes
	    // the bytes and `.dlc` describe the same delivery.
	    if (csp_tcp_recv(st, csp_buf_get_port(bp), csp_buf_get_xref(bp),
			     buf_heap_dout_ptr(st, bp), &n) == 1) {
		csp_buf_set_dlc_in(bp, (uint8_t)((n > 255) ? 255 : n));
		csp_buf_or_flags(st, b, BUF_F_RXPEND);
		buf_mark_fields(st, b);
	    }
	}
	else if (TR_IS_CON(csp_buf_get_transport(bp))) {
	    // THE CONSOLE WIRE. A STREAM, so this takes as MANY bytes as the
	    // buffer holds rather than one item, and what is left waits for the
	    // next cycle. Nothing is dropped for being overtaken the way a
	    // datagram is -- a byte has no newer version of itself.
	    //
	    // The wired mask is recomputed here, from the buffer table, so the
	    // print tap follows a /undo that drops the declaration. Both
	    // directions count: an `out console` buffer means the ring is being
	    // written even though nothing is read from it.
	    int which = (csp_buf_get_transport(bp) == TR_CONSOLE) ? CON_KEYS : CON_OUT;

	    if (csp_buf_get_dir(bp) & DIR_IN) {
		uint16_t n = csp_buf_get_nbytes(bp);
		// The mask was counted above, for routed and unrouted alike.
		if (csp_con_take(which, buf_heap_dout_ptr(st, bp), &n) == 1) {
		    csp_buf_set_dlc_in(bp, (uint8_t)((n > 255) ? 255 : n));
		    csp_buf_or_flags(st, b, BUF_F_RXPEND);
		    buf_mark_fields(st, b);
		}
	    }
	}
    }
    csp_con_wire(con);
}

// The synchronous transports, one place each for start and done.
//
// A 1-Wire ROM id, out of the string #param the buffer names, in the order
// the bus sends it: family code first. Written the way the device's own
// label or /onewire writes it -- "28ff641f0716a3c2", and dashes or spaces
// between the bytes are fine -- so anything that is not a hex digit is
// skipped. 0 unless exactly sixteen digits: an id not yet set (the empty
// default) is a sensor not configured, not a sensor called zero.
static int ow_rom(csp_rt_t* st, csp_buf_t* bp, uint8_t* rom)
{
    value_t v = csp_value(st, (index_t)csp_buf_get_port(bp));
    sindex_t h = (sindex_t)v.i;
    uint8_t len = csp_str_len(st, h);
    uint8_t i, k = 0;

    for (i = 0; i < len; i++) {
	uint8_t c = csp_str_char(st, h, i), x;
	if ((c >= '0') && (c <= '9'))      x = (uint8_t)(c - '0');
	else if ((c >= 'a') && (c <= 'f')) x = (uint8_t)(c - 'a' + 10);
	else if ((c >= 'A') && (c <= 'F')) x = (uint8_t)(c - 'A' + 10);
	else continue;
	if (k == 16)
	    return 0;                      // too long: not an id
	rom[k / 2] = (uint8_t)((k & 1) ? (rom[k / 2] | x) : (x << 4));
	k++;
    }
    return k == 16;
}

NOINLINE static int sync_start(csp_rt_t* st, csp_buf_t* bp, uint8_t* p, int rd)
{
    uint32_t x = csp_buf_get_xref(bp);
    uint16_t n = csp_buf_get_nbytes(bp);
    uint8_t rom[8];

    switch (csp_buf_get_transport(bp)) {
    case TR_I2C: return csp_i2c_start(st, x, p, n, rd);
    case TR_SPI: return csp_spi_start(st, x, p, n, rd);
    case TR_ONEWIRE:
	if (!rd || !ow_rom(st, bp, rom))
	    return -1;               // nothing to write; or no id set yet
	return csp_onewire_start(st, x, rom, p, n);
    default:     return -1;
    }
}

NOINLINE static int sync_done(csp_rt_t* st, csp_buf_t* bp, uint16_t* n)
{
    uint32_t x = csp_buf_get_xref(bp);
    uint8_t rom[8];

    switch (csp_buf_get_transport(bp)) {
    case TR_I2C: return csp_i2c_done(st, x, n);
    case TR_SPI: return csp_spi_done(st, x, n);
    case TR_ONEWIRE:
	if (!ow_rom(st, bp, rom))
	    return -1;               // the id was cleared mid-conversion
	return csp_onewire_done(st, x, rom, buf_heap_dout_ptr(st, bp), n);
    default:     return -1;
    }
}

// One chunk off a buffer's own transport into its shadow. Only the transports
// that can be ASKED are here: CAN arrives by frame id and is already in the
// buffer by the time a route looks at it, so a CAN source moves one delivery a
// cycle like a rule would -- the loop is for the streams, which is where the
// throughput went.
NOINLINE static int route_pull(csp_rt_t* st, csp_buf_t* bp, uint16_t* n)
{
    uint8_t* dst = buf_heap_dout_ptr(st, bp);

    switch (csp_buf_get_transport(bp)) {
    case TR_CONSOLE: return csp_con_take(CON_KEYS, dst, n);
    case TR_REPL:    return csp_con_take(CON_OUT, dst, n);
    case TR_UDP:     return csp_udp_recv(st, csp_buf_get_port(bp), csp_buf_get_xref(bp), dst, n);
    case TR_TCP:     return csp_tcp_recv(st, csp_buf_get_port(bp), csp_buf_get_xref(bp), dst, n);
    case TR_UART:    return csp_uart_recv(st, csp_buf_get_xref(bp), dst, n);
    case TR_SMS:     return csp_sms_recv(st, csp_buf_get_xref(bp), dst, n);
    default:         return 0;
    }
}

// And out the other end. 0 on success; anything else and the caller stops --
// NOTHING BLOCKS, so a link that will not take it now keeps the chunk for the
// ordinary output pass to retry next cycle.
NOINLINE static int route_push(csp_rt_t* st, csp_buf_t* bp,
			       const uint8_t* data, uint16_t n)
{
    switch (csp_buf_get_transport(bp)) {
    case TR_CONSOLE: csp_con_show(data, n); return 0;
    case TR_REPL:    csp_con_feed(st, data, n); return 0;
    case TR_UDP:     return csp_udp_send(st, csp_buf_get_xref(bp), csp_buf_get_port(bp), data, n);
    case TR_TCP:     return csp_tcp_send(st, csp_buf_get_xref(bp), csp_buf_get_port(bp), data, n);
    case TR_UART:    return csp_uart_send(st, csp_buf_get_xref(bp), data, n);
    case TR_SMS:     return csp_sms_send(st, csp_buf_get_xref(bp), data, n);
    case TR_CAN:     return csp_can_send(st, csp_buf_get_xref(bp), data, (uint8_t)n);
    default:         return -1;
    }
}

// THE ROUTES. Bytes arriving at one buffer go out another with no rule in
// between, which buys two things a rule cannot.
//
//   THE LOOP. A rule runs once per cycle and a buffer assignment carries four
//   bytes, so a relay written as rules topped out near 36 B/s whatever the link
//   could do. This moves CSP_ROUTE_BURST chunks.
//
//   THE CHUNKING. The chunk is the SMALLER of the two buffers, so a 64-byte
//   stream into an 8-byte CAN frame is framed by the runtime. That framing was
//   hand-written before, and it was written wrong -- the header sat where the
//   payload copy landed and the far end read the first typed character as a
//   command.
//
// Run by every port's csp_output whatever the latch says: the latch freezes
// what the RULES drive, and a route is a wire between transports -- a console
// over telnet or a serial line that went dead under `latch on` was a trap
// (Tony walked into it at once). The pause leaves them running for the same
// reason.
//
// LAST in the output pass, so a rule that also wrote the sink this cycle has
// already had its turn and the route's bytes are the ones that go (Tony,
// 2026-09-09). The data still LANDS in both buffers, so /state, a #field view
// and a rule can all watch it -- a route you cannot see is one you cannot
// debug, and the win is the loop, not skipping the buffer.
void csp_route_run(csp_rt_t* st)
{
    index_t r;
    uint8_t sms_out = 0;

    for (r = 0; r < st->nroute; r++) {
	csp_buf_t* src = &st->buf[st->route[r].src];
	csp_buf_t* dst = &st->buf[st->route[r].dst];
	uint16_t cap = (csp_buf_get_nbytes(src) < csp_buf_get_nbytes(dst)) ?
	    csp_buf_get_nbytes(src) : csp_buf_get_nbytes(dst);
	int k;

	// The interpreter's output going to a modem: the console marks which
	// of it answers a command and which is an event. See csp_con_ctx.
	if ((csp_buf_get_transport(src) == TR_REPL) &&
	    (csp_buf_get_transport(dst) == TR_SMS))
	    sms_out = 1;

	// A MESSAGE IN, AS ONE LINE. The editor takes it only when empty, so
	// the line that runs is the message and nothing typed at the console
	// is mixed into it -- and the line knows where it came from, which is
	// what restricts it and addresses the answer.
	if ((csp_buf_get_transport(src) == TR_SMS) &&
	    (csp_buf_get_transport(dst) == TR_REPL)) {
	    uint16_t n = csp_con_sms_room(st);
	    if ((n > 0) && (n > cap))
		n = cap;
	    if ((n > 0) && (route_pull(st, src, &n) == 1)) {
		csp_buf_set_dlc_in(src, (uint8_t)((n > 255) ? 255 : n));
		csp_buf_or_flags(st, st->route[r].src, BUF_F_RXPEND);
		buf_mark_fields(st, st->route[r].src);
		csp_con_feed_sms(st, buf_heap_dout_ptr(st, src), n);
	    }
	    continue;
	}

	for (k = 0; k < CSP_ROUTE_BURST; k++) {
	    uint16_t n = cap;
	    // ASK THE SINK FIRST. A pull takes bytes off a transport before
	    // anything knows where they are going, and what the sink cannot
	    // hold is simply gone -- the socket's own back-pressure has already
	    // been given up by then. Relaying a firmware image is what showed
	    // it: 2690 bytes of hex went in, the far end answered "ERR hex".
	    if (csp_buf_get_transport(dst) == TR_REPL) {
		uint16_t room = csp_con_room(st, CON_KEYS);
		if (room == 0)
		    break;             // the line editor is full: next cycle
		if (n > room)
		    n = room;
	    }
	    if (route_pull(st, src, &n) != 1)
		break;                 // nothing more waiting
	    if (n > cap)
		n = cap;
	    // Into the SOURCE's shadow it already went; publish the length the
	    // same way a delivery does, so a rule sees a whole one next cycle.
	    csp_buf_set_dlc_in(src, (uint8_t)((n > 255) ? 255 : n));
	    csp_buf_or_flags(st, st->route[r].src, BUF_F_RXPEND);
	    buf_mark_fields(st, st->route[r].src);
	    // And into the SINK's committed half, which is what output reads.
	    memcpy(buf_heap_din_ptr(st,dst), buf_heap_dout_ptr(st,src), n);
	    csp_buf_set_dlc(dst, (uint8_t)((n > 255) ? 255 : n));
	    if (route_push(st, dst, buf_heap_din_ptr(st, dst), n) < 0) {
		// Kept, not dropped: the ordinary output pass sends it next
		// cycle. Waiting here would stall every other buffer too.
		csp_buf_or_flags(st, st->route[r].dst, BUF_F_TX);
		break;
	    }
	}
    }
    // A /quit that came over a route, now that its answer has gone: hang up
    // what feeds the interpreter. Only TCP has a connection to close; a wire
    // or a bus just stops being talked to.
    if (csp_con_hangup_due()) {
	for (r = 0; r < st->nroute; r++) {
	    csp_buf_t* src = &st->buf[st->route[r].src];
	    if ((csp_buf_get_transport(&st->buf[st->route[r].dst]) == TR_REPL) &&
		(csp_buf_get_transport(src) == TR_TCP))
		csp_tcp_close(st, csp_buf_get_port(src));
	}
    }
    // Recomputed every pass, like the console wire mask: it follows a /undo
    // that drops the route as well as a line that adds one.
    csp_con_sms_wire(sms_out);
}

// UDP out, and the STARTS for the synchronous buses. Called from a port's
// csp_output, after csp_can_output.
void csp_buf_output(csp_rt_t* st)
{
    index_t b;

    for (b = 0; b < st->nbuf; b++) {
	csp_buf_t* bp = &st->buf[b];
	uint8_t tr = csp_buf_get_transport(bp);
	uint8_t fs = csp_buf_get_flags(bp);
	uint8_t dir = csp_buf_get_dir(bp);
	switch (tr) {
	case TR_UDP:
	    if (!(fs & (BUF_F_DIRTY|BUF_F_TX)))
		continue;
	    csp_buf_set_flags(bp, fs & ~(BUF_F_DIRTY|BUF_F_TX));
	    if (dir & DIR_OUT)
		// dlc, like CAN. It starts at nbytes, so a buffer nobody sets
		// it on sends whole as it always did -- but a program CAN now
		// say how many bytes this datagram carries, which is what makes
		// a byte stream over UDP expressible at all. Sending the whole
		// buffer padded with last cycle's bytes is not a length any
		// receiver can undo.
		csp_udp_send(st, csp_buf_get_xref(bp), csp_buf_get_port(bp),
			     buf_heap_din_ptr(st, bp), csp_buf_get_dlc(bp));
	    break;

	case TR_TCP:
	    if (!(fs & (BUF_F_DIRTY|BUF_F_TX)))
		continue;
	    // THE FLAGS SURVIVE A FAILED SEND, which is the whole difference
	    // from UDP. A datagram is fire-and-forget, so clearing first costs
	    // nothing; a TCP connection is not up on the cycle it is dialled,
	    // and clearing first threw away exactly the first thing anyone sent.
	    // It showed as `sys.Serial` arriving at the far end as `Serial`.
	    //
	    // dlc, like CAN and UDP: a stream carries what a rule put there, and
	    // the rest of the buffer is last cycle's bytes.
	    //
	    // A ROUTE SOURCE IS DIRTY BECAUSE IT RECEIVED -- the same trap as
	    // TR_REPL below. An `inout tcp` read by `#route Net Rp` sent every
	    // typed line straight back, so telnet showed each command twice. Its
	    // route moves its bytes; only a retry is this pass's business.
	    if ((fs & BUF_F_ROUTED) && !(fs & BUF_F_TX)) {
		csp_buf_set_flags(bp, fs & ~BUF_F_DIRTY);
		break;
	    }
	    if (dir & DIR_OUT) {
		if (csp_tcp_send(st, csp_buf_get_xref(bp), csp_buf_get_port(bp),
				 buf_heap_din_ptr(st, bp),
				 csp_buf_get_dlc(bp)) < 0)
		    break;              // not written: try again next cycle
	    }
	    csp_buf_set_flags(bp, fs & ~(BUF_F_DIRTY|BUF_F_TX));
	    break;

	case TR_UART:
	case TR_SMS:
	    if (!(fs & (BUF_F_DIRTY|BUF_F_TX)))
		continue;
	    // Like TCP: the flags survive a send that did not go, so a port
	    // whose FIFO is full keeps the bytes rather than dropping them --
	    // and a route source is not sent back what it received.
	    if ((fs & BUF_F_ROUTED) && !(fs & BUF_F_TX)) {
		csp_buf_set_flags(bp, fs & ~BUF_F_DIRTY);
		break;
	    }
	    if (dir & DIR_OUT) {
		if (((tr == TR_UART)
		     ? csp_uart_send(st, csp_buf_get_xref(bp),
				     buf_heap_din_ptr(st,bp),
				     csp_buf_get_dlc(bp))
		     : csp_sms_send(st, csp_buf_get_xref(bp),
				    buf_heap_din_ptr(st,bp),
				    csp_buf_get_dlc(bp))) < 0)
		    break;
	    }
	    csp_buf_set_flags(bp, fs & ~(BUF_F_DIRTY|BUF_F_TX));
	    break;

	case TR_CONSOLE:
	case TR_REPL:
	    // The far end of the wire from the input side above: TR_CONSOLE out
	    // is SHOWN on the serial port, TR_REPL out is fed to the interpreter
	    // as if it had been typed.
	    //
	    // dlc, not nbytes: a stream carries what a rule put there, and the
	    // rest of the buffer is last cycle's bytes. Sending those would
	    // repeat them.
	    if (!(fs & (BUF_F_DIRTY|BUF_F_TX)))
		continue;
	    csp_buf_set_flags(bp, fs & ~(BUF_F_DIRTY|BUF_F_TX));
	    // A ROUTE SOURCE IS DIRTY BECAUSE IT RECEIVED. An `inout repl` that
	    // a route reads from got the interpreter's output in its shadow,
	    // the commit marked it, and feeding that back in as typed made the
	    // interpreter read its own prompt -- "> > > >" into the line editor,
	    // one more every cycle. Its route already moves its bytes; only a
	    // retry (BUF_F_TX) is this pass's business.
	    if ((fs & BUF_F_ROUTED) && !(fs & BUF_F_TX))
		break;
	    if (dir & DIR_OUT) {
		if (tr == TR_CONSOLE)
		    csp_con_show(buf_heap_din_ptr(st,bp), csp_buf_get_dlc(bp));
		else
		    csp_con_feed(st, buf_heap_din_ptr(st, bp), csp_buf_get_dlc(bp));
	    }
	    break;

	case TR_I2C:
	case TR_SPI:
	case TR_ONEWIRE:
	    // ONE transfer in flight per buffer. Without BUF_F_BUSY a bus
	    // slower than the cycle gets a second transfer queued on top of the
	    // first every cycle and never drains -- and on a device with
	    // auto-incrementing registers the two would interleave into
	    // readings that are half one sample and half the next.
	    if (fs & BUF_F_BUSY)
		continue;
	    // An `in` buffer reads every cycle: that is what makes a sensor
	    // behave like an analog input rather than something to poke. An
	    // `out` one transfers only when a field changed or a rule asked.
	    if (!(dir & DIR_IN) && !(fs & (BUF_F_DIRTY|BUF_F_TX)))
		continue;
	    csp_buf_set_flags(bp, fs & ~(BUF_F_DIRTY|BUF_F_TX));
	    {
		int rd = (dir & DIR_IN) ? 1 : 0;
		// Reads land in the SHADOW half and writes come from the
		// committed one -- the same split every other transport uses,
		// so a rule that writes a field this cycle sends this cycle's
		// value and not the one being assembled.
		uint8_t* p = rd ?
		    buf_heap_dout_ptr(st,bp) : buf_heap_din_ptr(st,bp);
		int r = sync_start(st, bp, p, rd);
		if (r == 0)
		    csp_buf_or_flags(st, b, BUF_F_BUSY);
	    }
	    break;

	default:
	    break;
	}
    }
}

// bump-allocate heap bytes, return the offset (or 0xffff on overrun)
//
// The cursor is st->hp and not "behind the last buffer": most leaves take heap
// without taking a buffer entry now, so the buffer table has stopped being a
// record of what the heap has handed out.
NOINLINE static uint16_t csp_heap_alloc(csp_rt_t* st, uint16_t nbytes)
{
    uint16_t hp = (st->hp + 3) & ~3;   // 4-align: value_t access must be aligned
    // Sized by csp_estimate; an overrun means the estimate was short -- fail
    // loudly (see the driver's rt_start check) instead of scribbling.
    if ((uint32_t)hp + nbytes > st->heap_cap) {
	csp_set_error(st, ERR_TOO_MANY_DECLARATIONS);
	return 0xffff;
    }
    st->hp = hp + nbytes;
    return hp;
}

// The same for the DLOCAL region, which has its own cursor and size.
NOINLINE static uint16_t csp_lheap_alloc(csp_rt_t* st, uint16_t nbytes)
{
    uint16_t hp = (st->lhp + 3) & ~3;
    if ((uint32_t)hp + nbytes > st->lheap_cap) {
	csp_set_error(st, ERR_TOO_MANY_DECLARATIONS);
	return 0xffff;
    }
    st->lhp = hp + nbytes;
    return hp;
}

// The #locals something watches for change: an OP_CHG on one (`<-`, `?
// changed`), or its CURRENT-relative index handed to a function (changed(L),
// rising(L)). A changed() compares against the value the local had LAST
// cycle, so such a local has to keep it, and cannot share the frame -- see
// st->lframe. A constant that happens to equal a local's index costs that
// local nothing but its own slot.
//
// So does a local READ BEFORE ITS FORMULA HAS RUN this cycle -- `#local A =
// A + K', or one read above where it is computed: that reads last cycle's
// value too, which in the frame is whatever the instance before left there.

// Whether member m (CURRENT-relative) is stored to between the module's entry
// `ent' and `ip'. Forward, as the stream can only be walked.
NOINLINE static int stored_before(csp_rt_t* st, index_t ent, index_t ip, index_t m)
{
    index_t i;
    for (i = ent; i < ip; i = instr_next(st, i)) {
	csp_instr_t ci;
	index_t mem;
	csp_load_instr(st, i, &ci);
	switch (csp_instr_get_op(&ci)) {
	case OP_ST:  mem = csp_instr_get_m_mem(&ci); break;
	case OP_STI: mem = csp_instr_get_mi_mem(&ci); break;
	default: continue;
	}
	if ((OBJ(mem) == CURRENT) && (INDEX(mem) == m))
	    return 1;
    }
    return 0;
}

NOINLINE static void local_watch_scan(csp_rt_t* st)
{
    index_t reg_imm[MAX_REGS];
    index_t i, ent = BAD_INDEX;

    memset(reg_imm, 0, sizeof(reg_imm));
    for (i = 0; i < st->ps.nn; i = instr_next(st, i)) {
	csp_instr_t ci;
	index_t m = BAD_INDEX;
	csp_load_instr(st, i, &ci);
	switch (csp_instr_get_op(&ci)) {
	case OP_ENTER:
	    ent = i;
	    break;
	case OP_LEAVE:
	    ent = BAD_INDEX;
	    break;
	case OP_LD: {
	    index_t mem = csp_instr_get_m_mem(&ci);
	    if ((ent != BAD_INDEX) && (OBJ(mem) == CURRENT) &&
		(INDEX(mem) < st->ps.nd) && decl(st, INDEX(mem), local) &&
		(decl(st, INDEX(mem), type) == DECL_VARIABLE) &&
		!stored_before(st, ent, i, INDEX(mem)))
		m = INDEX(mem);
	    break;
	}
	case OP_LI:
	case OP_LIU:
	    reg_imm[csp_instr_get_i_x(&ci)] = (index_t)csp_instr_get_i_imm(&ci);
	    break;
	case OP_ARG:
	    if (OBJ(reg_imm[csp_instr_get_i_x(&ci)]) == CURRENT)
		m = INDEX(reg_imm[csp_instr_get_i_x(&ci)]);
	    break;
	case OP_CHG:
	    m = INDEX(csp_instr_get_m_mem(&ci));
	    break;
	default:
	    break;
	}
	if (m < st->ps.nd)
	    bitset_set(st->lwatch, m);
    }
}

// A module with an instance among its members runs that instance's body in
// the middle of its own, so its locals cannot be in the frame the inner one
// writes.
NOINLINE static int module_nests(csp_rt_t* st, index_t mx)
{
    int j, base = INDEX(mx) + 1, dn = decl(st, INDEX(mx), md_n);
    for (j = 0; j < dn; j++)
	if (decl(st, base + j, type) == DECL_OBJECT)
	    return 1;
    return 0;
}

// Whether member declaration j, a #local, goes in the shared frame. Only a
// formula does: a `#local out` is read from outside, and a `#local in` is
// bound before its instance runs but holds its default for as long as nothing
// binds it -- an initial value, so state. The module-level conditions (an
// instance, not Main; no instance inside) are the caller's.
NOINLINE static int local_shares(csp_rt_t* st, csp_decl_t* d, index_t j)
{
    return !st->reactive && st->lwatch &&
	(csp_decl_get_type(d) == DECL_VARIABLE) && csp_decl_get_local(d) &&
	!csp_decl_get_bound(d) && (csp_decl_get_dir(d) == DIR_NONE) &&
	!bitset_tst(st->lwatch, j);
}

// bump-allocate a buffer in the heap, return its id (or BAD_INDEX)
NOINLINE static index_t csp_buf_alloc(csp_rt_t* st, uint16_t nbytes,
				      uint8_t transport, uint32_t xref,
				      pindir_t dir)
{
    index_t b = st->nbuf;
    uint16_t hp;
    csp_buf_t* bp;
    if (b >= st->buf_cap) {
	csp_set_error(st, ERR_TOO_MANY_DECLARATIONS);
	return BAD_INDEX;
    }
    if ((hp = csp_heap_alloc(st, nbytes)) == 0xffff)
	return BAD_INDEX;
    bp = &st->buf[b];
    csp_buf_set_hp(bp, hp);
    csp_buf_set_nbytes(bp, nbytes);
    csp_buf_set_transport(bp, transport);
    csp_buf_set_xref(bp, xref);
    csp_buf_set_dir(bp, dir);
    csp_buf_set_flags(bp, 0);
    csp_buf_set_dlc(bp, nbytes);      // send the whole frame unless told less
    csp_buf_set_dlc_in(bp, nbytes);   // and the same before anything arrives
    csp_buf_set_owner(bp, BAD_INDEX); // setup_buffer fills this in; setup_slot
				       // has no leaf of its own to record
    st->nbuf++;
    return b;
}

// allocate storage for a #buffer and point its own view at the whole buffer
//
// READ THE DECL ONCE. `decl(st,i,fld)` loads the record and reads one field, and
// csp_get_decl is NOINLINE and returns the whole csp_decl_t by value -- so
// every field access is a call plus a full 8-byte spill to a fresh stack slot
// (gcc cannot scalarise it: the union's bitfield arms need the temporary to
// have an address, and a non-pure call cannot be CSE'd). This function used to
// have eight of them, seven on the SAME decl: 628 bytes and a 64-byte stack
// frame for what is a handful of field copies. One local copy is the fix, and
// it applies to every setup_* here.
NOINLINE int setup_buffer(csp_rt_t* st, index_t ix)
{
    csp_decl_t d;
    // Only a real #buffer carries bf.nbytes. This function is shared with the
    // storage a plain #variable gets, and there the size lives in res.
    int is_buf;
    uint16_t res, nbytes;
    uint8_t transport;
    uint32_t xref = 0;
    uint16_t port = 0;
    index_t b;
    csp_view_t* vw;
    // The slot index once, for both exits. NOT the pointer: csp_buf_alloc is
    // between here and the buffer exit, and a table that moves would take a
    // held pointer with it.
    index_t vi;

    csp_load_decl(st, INDEX(ix), &d);
    vi        = st_index(st, ix);
    is_buf    = (csp_decl_get_type(&d) == DECL_BUFFER);
    res       = is_buf ? csp_decl_get_bf_nbytes(&d)*8 : GET_RES(csp_decl_get_res(&d));
    nbytes    = (res + 7) >> 3;
    transport = is_buf ? csp_decl_get_bf_transport(&d) : TR_NONE;

    // A plain #variable OWNS its bytes and nothing can view into it, so it takes
    // heap and no buffer entry. Only a real #buffer needs the other fifteen
    // bytes of a csp_buf_t -- a transport, a frame id, a dlc, an owner
    // back-reference -- and only a #buffer can be a view parent.
    if (!is_buf) {
	uint16_t hp;
	// A #local takes its one copy from DLOCAL -- see VIEW_F_LOCAL.
	int local = csp_decl_get_local(&d);
	if (local && (st->lfp != 0xffff) && local_shares(st, &d, INDEX(ix))) {
	    hp = (st->lfp + 3) & ~3;        // the frame: sized by csp_estimate
	    st->lfp = hp + nbytes;
	}
	else
	    hp = local ? csp_lheap_alloc(st, nbytes) : csp_heap_alloc(st, nbytes);
	if (hp == 0xffff)
	    return -1;
	vw = &st->view[vi];
	csp_view_set_kind(vw, VIEW_OWN);
	csp_view_set_vt(vw, csp_decl_get_vt(&d));
	csp_view_set_pos(vw, hp);
	csp_view_set_len(vw,(res > VIEW_MAX_LEN) ? VIEW_MAX : (uint8_t)(res - 1));
	csp_view_set_endian(vw, E_NATIVE);
	csp_view_set_flags(vw, (((res & 7) == 0) ? VIEW_F_SIMPLE : 0) |
			   (local ? VIEW_F_LOCAL : 0));
	return 0;
    }

    // The endpoint, out of its constant. EVERY transport but TR_NONE has one --
    // this used to test for TR_CAN alone, which was right when CAN was the only
    // one and became a UDP buffer with an address of zero the moment it was not.
    if (transport != TR_NONE) {
	csp_decl_t id;
	csp_load_decl(st, INDEX(csp_decl_get_bf_id(&d)), &id);
	xref = (uint32_t)csp_decl_get_cn_init(&id).i;
	// A NET endpoint is TWO constants -- see csp_bufdecl_t. The address is
	// the one just read; the port is the next one along, which
	// csp_parse_buffer guaranteed is adjacent.
	if ((transport == TR_UDP) || (transport == TR_TCP)) {
	    csp_decl_t pn;
	    csp_load_decl(st, INDEX(csp_decl_get_bf_id(&d)) + 1, &pn);
	    port = (uint16_t)csp_decl_get_cn_init(&pn).i;
	}
	// 1-Wire: the second constant names the #param holding the ROM id,
	// and `port` keeps it -- the id itself is read from the #param at
	// every transfer, so a `>` that changes it takes effect at once.
	else if (transport == TR_ONEWIRE) {
	    csp_decl_t pn;
	    csp_load_decl(st, INDEX(csp_decl_get_bf_id(&d)) + 1, &pn);
	    port = (uint16_t)csp_decl_get_cn_init(&pn).i;
	}
    }
    if ((b = csp_buf_alloc(st, nbytes, transport, xref, csp_decl_get_dir(&d))) == BAD_INDEX)
	return -1;
    {
	// Hoisted, like every run of setters -- see doc/AVR_CODE_SIZE.md.
	csp_buf_t* bp_ = &st->buf[b];

	csp_buf_set_port(bp_, port);
	csp_buf_set_owner(bp_, ix);   // ix, not the leaf: csp_enq_elist wants
				      // the object-qualified index
    }
    vw = &st->view[vi];
    csp_view_set_kind(vw, VIEW_HEAP);
    csp_view_set_vt(vw, csp_decl_get_vt(&d));
    csp_view_set_buf(vw, b);
    csp_view_set_pos(vw, 0);
    // A whole-frame view would need len up to 511, but len is 8 bits. Cap it:
    // the frame is read and written field by field, and the whole-buffer view
    // only matters for a plain #buffer used as one value.
    csp_view_set_len(vw, (res > VIEW_MAX_LEN) ? VIEW_MAX : (uint8_t)(res - 1));
    csp_view_set_endian(vw, E_NATIVE);
    csp_view_set_flags(vw, ((res & 7) == 0) ? VIEW_F_SIMPLE : 0);
    return 0;
}

// A variable lives in the heap: bound -> a view into an existing buffer,
// otherwise its own auto-buffer seeded with the init value. Works for globals
// and per-object fields alike (st_index/decl pick the right slot/template).
// Leaf of the buffer that decl `ix` is a view into. ca.id holds the parent's
// DECL index, which is not a leaf: for a member of an object, a parent that is
// a member of the SAME module lives in that object's storage, while a global
// parent does not. Getting this wrong aliases every instance onto the module
// template's slot.
NOINLINE static int parent_leaf(csp_rt_t* st, index_t ix)
{
    index_t p = decl(st, INDEX(ix), ca_id);
    // OBJ(ix) is a one-bit selector, so the object number comes from st->cur --
    // which the per-object setup loop points at the instance being built, exactly
    // as OP_NEW does during execution.
    int m = OBJ(ix) ? st->cur : 0;
    if (m != 0) {
	index_t ox = st->object[m];
	index_t mx = decl(st, INDEX(ox), mq_mx);
	int base = INDEX(mx) + 1;
	int dn = decl(st, INDEX(mx), md_n);
	if (((int)p >= base) && ((int)p < base + dn))
	    return st_index_obj(st, m, p);   // this instance's parent
    }
    return p;                                // a global parent (base 0)
}

NOINLINE int setup_variable(csp_rt_t* st, index_t ix)
{
    csp_decl_t d;
    csp_view_t* vw = &st->view[st_index(st, ix)];

    csp_load_decl(st, INDEX(ix), &d);
    if (csp_decl_get_bound(&d)) {                            // bit-field view into a buffer
	csp_view_t* pv = &st->view[parent_leaf(st, ix)];
	setup_view_values(vw, csp_decl_get_vt(&d), csp_view_get_buf(pv), &d);
	return 0;
    }
    if (setup_buffer(st, ix) < 0)         // its own storage (DLOCAL for a #local)
	return -1;
    {
	// Read once. va_init is 32 bits, so the accessor is four byte loads and
	// a shift each -- and the two slots get the same value by definition.
	value_t init = decl_init(&d, csp_decl_get_va_init(&d));

	csp_heap_set(st, vw, DIN,  init);
	csp_heap_set(st, vw, DOUT, init);
    }
    return 0;
}

// config+value types (constant/digital/analog/timer) live as a value_t struct
// of their own. Take the heap bytes and point a VIEW_SLOT at them; the caller
// then fills it through the normal csp_dio_slot(s)/PART path.
//
// No csp_buf_t. Nothing can view into one of these -- `bind` refuses anything
// that is not a #buffer -- so the only field such a leaf ever wanted from a
// buffer was the heap offset, and that is in the view now.
//
// A #constant or #param takes ONE copy, from DLOCAL. No rule writes one
// (ERR_ASSIGN_TO_PARAM), and everything that does -- setup, an override, `>` --
// wrote the same value to both slots, so the DOUT copy only ever mirrored DIN.
NOINLINE int setup_slot(csp_rt_t* st, index_t ix)
{
    csp_decl_t d;
    uint16_t hp;
    csp_view_t* vw;
    int one;

    csp_load_decl(st, INDEX(ix), &d);
    one = (csp_decl_get_type(&d) == DECL_CONSTANT);
    hp = one ? csp_lheap_alloc(st, sizeof(value_t)) :
	csp_heap_alloc(st, sizeof(value_t));
    if (hp == 0xffff)
	return -1;
    vw = &st->view[st_index(st, ix)];
    csp_view_set_kind(vw, VIEW_SLOT);
    csp_view_set_vt(vw, csp_decl_get_vt(&d));
    csp_view_set_pos(vw, hp);
    csp_view_set_flags(vw, one ? VIEW_F_LOCAL : 0);
    return 0;
}

// A device leaf is listed ONCE, whatever direction it was declared with. A pin
// filed by its declared direction is missing from the other phase the moment a
// rule turns it round, and "every pin can change direction" is the whole point.
// A #field with no direction is not device I/O at all and stays out.
// add_io is a WORD now (utils/words.terms): it appends to st->io[] through
// the generated table accessors, which carry io_cap as their own bound.
#define add_io(st, ix) ((void)csp_add_io((st), (ix)))


// A constant's slot AND its value. Split out because it is the one arm of
// setup_decl that is pointers and a value_t -- the rest is a dispatch on the
// declaration's type, which is a word (utils/words.terms).
NOINLINE int setup_constant(csp_rt_t* st, index_t ix)
{
    value_t* iptr;
    value_t* optr;
    csp_decl_t d;

    if (setup_slot(st, ix) < 0)
	return -1;
    csp_load_decl(st, INDEX(ix), &d);
    csp_dio_slots(st, ix, &iptr, &optr);
    *iptr = *optr = decl_init(&d, csp_decl_get_cn_init(&d));
    return 0;
}

// setup_decl is a WORD now (utils/words.terms): a switch on what the
// declaration IS, one word per kind, and the leaves that need pointers or a
// value_t stay here as natives.
#define setup_decl(st, ix, d) ((void)(d), csp_setup_decl_w((st), (ix)))


// Decl index -> buffer id. A buffer carries its owner and there are few of
// either, so a scan beats a map that has to be kept in step with both.
// buf_of_decl is a WORD now (utils/words.terms), on the buf_owner phrase.

// Resolve every #route once the buffers exist.
//
// The SOURCE is marked BUF_F_ROUTED so the ordinary input pass leaves it alone:
// one owner per buffer. With both pulling, the chunk the input pass took would
// land in the buffer and never be sent -- a silent hole in the stream, which is
// the failure this whole area keeps producing.
NOINLINE static int setup_routes(csp_rt_t* st)
{
    int i, n = 0;

    st->nroute = 0;
    st->route = NULL;
    n = (int)csp_count_of_type(st, DECL_ROUTE);
    if (n == 0)
	return 0;
    if ((st->route = (csp_rpair_t*)csp_mid_alloc(st,
			(size_t)n * sizeof(csp_rpair_t))) == NULL) {
	csp_set_error(st, ERR_OUT_OF_MEMORY);
	return -1;
    }
    for (i = csp_next_of_type(st, 0, DECL_ROUTE); i < st->ps.nd;
	 i = csp_next_of_type(st, (index_t)(i + 1), DECL_ROUTE)) {
	csp_decl_t d;
	index_t sb, db;
	csp_load_decl(st, i, &d);
	sb = csp_buf_of_decl(st, (index_t)csp_decl_get_rt_src(&d));
	db = csp_buf_of_decl(st, (index_t)csp_decl_get_rt_dst(&d));
	// A route whose ends did not both become buffers is dropped rather than
	// half-built. csp_parse_route already refused anything that is not a
	// #buffer, so this is the belt to that brace.
	if ((sb == BAD_INDEX) || (db == BAD_INDEX))
	    continue;
	st->route[st->nroute].src = sb;
	st->route[st->nroute].dst = db;
	st->nroute++;
	csp_buf_or_flags(st, sb, BUF_F_ROUTED);
    }
    return 0;
}

// Count the buffer/heap/io a single value-leaf decl `j` needs, mirroring the
// setup_* functions (which decls get a buffer, its byte size, and whether it is
// device I/O). Used by csp_estimate; must track those functions to stay exact.
NOINLINE static void est_leaf(csp_rt_t* st, int j, csp_estimate_t* e)
{
    uint16_t nbytes;              // matches csp_buf_t.nbytes; see csp_estimate_t.heap
    csp_decl_t d;
    csp_load_decl(st, j, &d);

    switch (csp_decl_get_type(&d)) {
    case DECL_VARIABLE:
	if (csp_decl_get_bound(&d))                          // bit-field view: shares a buffer
	    return;
	nbytes = (GET_RES(csp_decl_get_res(&d)) + 7) >> 3;
	if (csp_decl_get_local(&d)) {                         // one copy, in DLOCAL
	    e->lheap += (uint16_t)((nbytes + 3) & ~3u);
	    return;
	}
	break;
    case DECL_BUFFER:
	nbytes = csp_decl_get_bf_nbytes(&d);                // #buffer: size is in bf.nbytes
	break;
    case DECL_TIMER:
	e->nt++;                              // timer list entry (setup_timer)
	nbytes = sizeof(value_t);
	break;
    case DECL_CONSTANT:                       // one copy, in DLOCAL
	e->lheap += (uint16_t)sizeof(value_t);
	return;
    case DECL_DIGITAL:
    case DECL_ANALOG:
	nbytes = sizeof(value_t);
	e->nio++;                             // listed whatever the direction
	break;
    case DECL_FIELD:
	// A field is a view into its #buffer, which is counted as a buffer in
	// its own right. Only the I/O list entry belongs here.
	if (csp_decl_get_dir(&d) & DIR_INOUT) e->nio++;
	return;
    default:
	return;                               // module/end/object/view: no storage
    }
    // Only a real #buffer takes a csp_buf_t. Every other leaf owns its bytes and
    // carries the heap offset in its view -- see view_kind_t. Counting a buffer
    // for each of them was 16 bytes of table per declaration.
    if (csp_decl_get_type(&d) == DECL_BUFFER)
	e->nbuf++;
    e->heap += (uint16_t)((nbytes + 3) & ~3u);   // 4-aligned like csp_heap_alloc
}

// Memory an already-parsed program needs, WITHOUT running csp_rt_start: the same
// global + per-object walk (offs build included), counting only. nleaf must be
// exact (it sizes view[]/dset); nbuf/heap/ni/no match the setup_* allocations.
NOINLINE void csp_estimate(csp_rt_t* st, csp_estimate_t* e)
{
    int i, in_module = 0;
    index_t nd = st->ps.nd;
    int offs = nd;                            // top: one past the last leaf (== rt_start)

    e->nleaf = nd;                            // globals occupy leaves [0, nd)
    e->nbuf = e->nio = e->nt = 0;
    e->nobj = e->nm = 0;
    e->heap = 0;
    e->lheap = 0;
    e->lframe = 0;

    for (i = 0; i < (int)nd; i++) {           // globals
	switch (decl(st,i,type)) {
	case DECL_MODULE: in_module = 1; e->nm++; break;
	case DECL_END:    in_module = 0; break;
	case DECL_OBJECT: e->nobj++; break;       // handled in the object pass
	default:
	    if (!in_module) est_leaf(st, i, e);
	    break;
	}
    }
    for (i = 0; i < (int)nd; i++) {           // objects: offs build + members
	index_t mx;
	int dn, base, j, top, frame;
	csp_decl_t od;
	csp_load_decl(st, i, &od);
	if (csp_decl_get_type(&od) != DECL_OBJECT)
	    continue;
	mx = csp_decl_get_mq_mx(&od);
	dn = decl(st, INDEX(mx), md_n);
	base = INDEX(mx) + 1;                  // members' decl indices: base..base+dn-1
	top = offs + dn;                      // one past this object's last leaf
	if (top > (int)e->nleaf) e->nleaf = top;
	frame = module_nests(st, mx) ? -1 : 0;
	for (j = 0; j < dn; j++) {
	    csp_decl_t md;
	    csp_load_decl(st, base + j, &md);
	    if ((frame >= 0) && local_shares(st, &md, (index_t)(base + j))) {
		frame = ((frame + 3) & ~3) +
		    ((GET_RES(csp_decl_get_res(&md)) + 7) >> 3);
		continue;
	    }
	    est_leaf(st, base + j, e);
	}
	frame = (frame + 3) & ~3;             // the own slots after it stay aligned
	if (frame > (int)e->lframe)
	    e->lframe = (uint16_t)frame;
	offs += dn;
    }
    e->lheap += e->lframe;
}

// Lay the whole program out again: the reactive graph, then the leaf/device
// setup. These two used to be called separately, which was fine while each
// malloc'd its own tables -- but they now bump-allocate from one shared middle
// region, so running rt_start alone would hand csr's tables out a second time.
// One entry point keeps the region consistent, and it also means a declaration
// added at the prompt rewires the graph (running rt_start alone left the new
// decl above graph_n, i.e. with no edges, so it never fired reactively).
// Walk the instruction stream and, for every rule whose NUMBER is in dis_rule,
// set the bit for that rule's OP_RULE ip in dis_ip. Also refreshes n_rule_no.
//
// Rule N is the Nth OP_RULE that is a rule (csp_is_rule), 1-based. Every rule emits
// exactly one -- an unguarded rule gets an always-true LI first -- so the
// sequence has no holes. Note this is NOT the reactive ordinal from
// number_rules, which also numbers module entries and range-base bodies.
//
// Keying on the OP_RULE rather than on the rule's first instruction is
// deliberate. A rule's start can only be inferred statically, and the set of
// instructions that end a csp_eval_rule call is larger than it looks
// (OP_NEXT, OP_ENTER, OP_NEW, OP_LEAVE, and OP_INSTATE when it skips a block).
// Getting that list wrong put a disable bit on an OP_LEAVE, whose skip then
// swallowed the matching pops and ran the object stack off its end. The
// OP_RULE ip needs no inference: it is right here in the walk.
//
// A #local's formula, an instance's binding and the default an instance gets
// for a #local ... in it leaves unbound compile to OP_RULE too, but they are
// not rules: each says what a local IS this cycle. They take no number and
// #disable cannot switch them off -- a local frozen at its last value would
// only be confusing.
NOINLINE index_t csp_n_rules(csp_rt_t* st)
{
    index_t i, no = 0;
    for (i = 0; i < st->ps.nn; i = instr_next(st, i)) {
	if (csp_is_rule(st, i))
	    no++;
    }
    return no;
}

// True for an OP_RULE that binds a local rather than acts (see above). Told
// apart by its target: a local is stored to only from its own formula or
// binding, since coerce_assign refuses every other assignment to one.
// Decided by the FIRST store: `L = f` has one, and a rule that starts by
// writing a variable can write no local after it.
NOINLINE int csp_rule_binds(csp_rt_t* st, index_t ri)
{
    index_t i, m;

    for (i = ri + 1; i < st->ps.nn; i++) {
	opcode_t op = csp_iop(st, i);
	if (op == OP_NEXT)
	    break;
	if (op == OP_STI)
	    m = INDEX(instr(st, i, mi_mem));
	else if ((op == OP_ST) || (op == OP_STIMP))
	    m = INDEX(instr(st, i, m_mem));
	else
	    continue;
	// A #param carries the local bit too, and a rule may write one.
	return (decl(st, m, type) == DECL_VARIABLE) && decl(st, m, local);
    }
    return 0;
}

// An OP_RULE that is a rule: it has a number and #disable reaches it.
int csp_is_rule(csp_rt_t* st, index_t i)
{
    return (csp_iop(st, i) == OP_RULE) && !csp_rule_binds(st, i);
}

// `keep`: the table the last rebuild laid out, to mark again in place (a
// #disable while running, csp_cycle); NULL after csp_mid_reset, which has
// already taken it back.
NOINLINE static int build_dis_ip(csp_rt_t* st, set_group_t* keep)
{
    index_t i;
    int no = 0;
    int any = 0;

    if (keep != NULL)
	memset(keep, 0, (size_t)BITSET_GROUPS(st->ps.nn) * sizeof(set_group_t));
    st->dis_ip = keep;
    st->dis_stale = 0;
    st->n_rule_no = 0;
    if (st->ps.nn == 0)
	return 0;
    for (i = 0; i < BITSET_GROUPS(MAX_DIS_RULES); i++)
	any |= (st->dis_rule[i] != 0);

    for (i = 0; i < st->ps.nn; i = instr_next(st, i)) {
	if (!csp_is_rule(st, i))
	    continue;
	no++;
	// Allocate lazily: a program with nothing disabled never pays for the
	// table, and a failed allocation leaves dis_ip NULL (nothing is
	// skipped) rather than silently skipping the wrong rules.
	if (any && (no <= MAX_DIS_RULES) && bitset_tst(st->dis_rule, no-1)) {
	    if (st->dis_ip == NULL) {
		st->dis_ip = (set_group_t*)csp_mid_alloc(st,
			      (size_t)BITSET_GROUPS(st->ps.nn) * sizeof(set_group_t));
		// Nothing is skipped when this is NULL, which means every rule
		// the operator DISABLED runs anyway. Silence there is the same
		// failure csp_csr used to have, one table over.
		if (st->dis_ip == NULL) {
		    st->n_rule_no = (index_t)no;
		    csp_set_error(st, ERR_OUT_OF_MEMORY);
		    return -1;
		}
	    }
	    bitset_set(st->dis_ip, i);
	}
    }
    st->n_rule_no = (index_t)no;
    return 0;
}

int csp_rebuild(csp_rt_t* st)
{
    int r = 0;

    csp_mid_reset(st);          // forget the old layout; everything below re-bumps
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    if (st->reactive)
	r = csp_csr(st);
#endif
    // rule numbers -> start ips, after mid_reset. Still run when the graph
    // failed: n_rule_no is read by the listing, and a half-built table is worse
    // than a complete one nobody uses.
    if (build_dis_ip(st, NULL) < 0)
	r = -1;
#if defined(CSP_HAVE_FIRED)
    st->fired_ip = NULL;
    st->fired_nq = st->ps.nq;
    if (st->fired_on && (st->ps.nn > 0)) {
	size_t sz = (size_t)BITSET_GROUPS(st->ps.nn * (st->ps.nq + 1)) *
	    sizeof(set_group_t);
	if ((st->fired_ip = (set_group_t*)csp_mid_alloc(st, sz)) == NULL) {
	    csp_set_error(st, ERR_OUT_OF_MEMORY);
	    r = -1;
	}
	else
	    memset(st->fired_ip, 0, sz);
    }
#endif
    // Everything emitted so far is now covered: clear both staleness signals.
    st->graph_rules = st->n_rule_emit;
    st->edited = 0;
    // rt_start LAST, and its failure wins nothing over an earlier one -- both
    // are ERR_OUT_OF_MEMORY and csp_set_error keeps the first. What matters is
    // that a table csp_csr could not lay out now REACHES the caller: every one
    // of those used to return void into a rebuild that answered 0, and the line
    // that caused it was told "OK".
    if (csp_rt_start(st) < 0)
	r = -1;
    return r;
}

// given an object index get index of module def
NOINLINE static index_t get_mq_m(csp_rt_t* st, index_t ix)
{
    index_t mx = decl(st, INDEX(ix), mq_mx);  // module def
    return mx;
}

// given a module def index return number of elements
NOINLINE static ivalue_t get_md_n(csp_rt_t* st, index_t mx)
{
    return decl(st, INDEX(mx), md_n);
}

// copy constant and init values
// setup input, output and timer lists
//
// Two declaration names, compared through the string table. Both sides are
// positions, so neither can be handed to csp_str_eq (which wants a char*).
NOINLINE static int name_eq(csp_rt_t* st, sindex_t a, sindex_t b)
{
    uint8_t la, i;
    if ((a == 0) || (b == 0))
	return 0;
    // A name's LENGTH sits at pos-1 and its characters at pos -- the layout
    // csp_str_eq reads, and the reason this cannot just call it: both sides
    // here are positions, not a char*.
    la = csp_str_len(st, a);
    if (la != csp_str_len(st, b))
	return 0;
    for (i = 0; i < la; i++)
	if (csp_str_char(st, a, i) != csp_str_char(st, b, i))
	    return 0;
    return 1;
}

// Is this declaration a #param? DECL_CONSTANT with the `local` bit -- the same
// trick #local plays on DECL_VARIABLE.
static int is_param(const csp_decl_t* d)
{
    return (csp_decl_get_type(d) == DECL_CONSTANT) && csp_decl_get_local(d)
	&& (csp_decl_get_name(d) != 0);
}

// The module whose body declares `di`, or BAD_INDEX for a global. A module's
// members are the md_n declarations straight after it.
//
// Needed because a param override is found BY NAME, and two modules may each
// have a `#param Flags': the second is that module's own member, not a saved
// value for the first. Matched across modules, Output.Flags was applied onto
// Input.Flags -- through a global index, so the value landed in whatever global
// slot that index named. It was the program's State, the loose rules stopped,
// and nothing said why.
static index_t decl_scope(csp_rt_t* st, index_t di)
{
    index_t i = 0;
    while (i < di) {
	csp_decl_t d;
	csp_load_decl(st, i, &d);
	if (csp_decl_get_type(&d) == DECL_MODULE) {
	    index_t n = csp_decl_get_md_n(&d);
	    if (di <= i + n)
		return i;
	    i = i + n + 1;          // the body; the loop's i++ steps over #end
	}
	i++;
    }
    return BAD_INDEX;
}

// The RAM override declared for param `di`, or BAD_INDEX. A param that has one
// is not what any listing should show: its cn.init is the value the program
// SHIPPED with, and the override is the value it runs with.
index_t csp_param_shadow(csp_rt_t* st, index_t di)
{
    csp_decl_t d;
    index_t i;
    csp_load_decl(st, di, &d);
    if (!is_param(&d))
	return BAD_INDEX;
    // From di+1, not from the RAM base: a shadow is always LATER than what it
    // sets, and starting at rom_nd made a shadow that happened to BE the first
    // RAM declaration find itself -- so the listing suppressed both rows and
    // the param vanished.
    for (i = di + 1; i < st->ps.nd; i++) {
	csp_decl_t o;
	csp_load_decl(st, i, &o);
	if (is_param(&o) && name_eq(st, csp_decl_get_name(&o), csp_decl_get_name(&d))
	    && (decl_scope(st, i) == decl_scope(st, di)))
	    return i;
    }
    return BAD_INDEX;
}

// The reverse: the param this RAM declaration SETS, or BAD_INDEX when it is a
// declaration in its own right.
index_t csp_param_target(csp_rt_t* st, index_t di)
{
    csp_decl_t d;
    index_t j;
    csp_load_decl(st, di, &d);
    if (!is_param(&d))
	return BAD_INDEX;
    for (j = 0; j < di; j++) {
	csp_decl_t t;
	csp_load_decl(st, j, &t);
	if (is_param(&t) && name_eq(st, csp_decl_get_name(&d), csp_decl_get_name(&t))
	    && (decl_scope(st, j) == decl_scope(st, di)))
	    return j;
    }
    return BAD_INDEX;
}

// Apply #param overrides.
//
// A RAM param whose name matches an EARLIER param is not a declaration of its
// own: it is a saved value FOR that one. That is how `#param Kp = 9` works
// against a Kp baked into ROM -- the ROM declaration's cn.init sits in flash and
// cannot be written, but the slot it was seeded into is RAM, and the override
// rides into EEPROM as an ordinary RAM declaration with no new format.
//
// Here rather than in csp_compile.c because the EEPROM patch is loaded by every
// firmware, including an exec-only one that has no compiler at all.
//
// By NAME -- meaning the CHARACTERS, compared through the string table -- and
// not by comparing the two `name` fields, which are string POSITIONS. They never
// match: csp_new_decl calls new_string unconditionally, with no lookup, so the
// override's "Kp" is a second copy at its own position even though the ROM
// string table already holds that exact word. (add_state and push_str do look a
// string up first; declaration names do not.)
//
// It is NOT about surviving a reflash. csp_eeprom_load rejects the whole save
// when rom_header.crc_hdr moves, so a patch never crosses a changed program in
// the first place -- see the note there.
// `can Id', `tcp Port': an endpoint that names a #param takes its value NOW --
// after the patch overrides and the settings, before any transport opens (a
// transport opens on the first cycle that sends or receives). setup_buffer
// left the reference where the value goes.
NOINLINE static void ep_bind(csp_rt_t* st)
{
    index_t b;

    for (b = 0; b < st->nbuf; b++) {
	csp_buf_t* bp = &st->buf[b];
	uint8_t tr = csp_buf_get_transport(bp);
	index_t ox = csp_buf_get_owner(bp);
	csp_decl_t d;
	uint32_t ep;
	if (((tr != TR_CAN) && (tr != TR_UDP) && (tr != TR_TCP)) ||
	    (ox == BAD_INDEX))
	    continue;
	csp_load_decl(st, INDEX(ox), &d);
	// CAN: the one constant. UDP, TCP: the port, the second of the pair.
	csp_load_decl(st, INDEX(csp_decl_get_bf_id(&d)) + (tr != TR_CAN), &d);
	ep = (uint32_t)csp_decl_get_cn_init(&d).u;
	if (!CSP_EP_IS_PARAM(ep))
	    continue;
	ep = csp_value(st, MAKE_INDEX(0, CSP_EP_DECL(ep))).u;
	if (tr == TR_CAN)
	    csp_buf_set_xref(bp, ep);
	else
	    csp_buf_set_port(bp, (uint16_t)ep);
    }
}

NOINLINE static void apply_param_overrides(csp_rt_t* st)
{
    index_t i;

    for (i = st->rom_nd; i < st->ps.nd; i++) {
	index_t j = csp_param_target(st, i);
	value_t* iptr;
	value_t* optr;
	if (j == BAD_INDEX)
	    continue;
	csp_dio_slots(st, MAKE_INDEX(0, j), &iptr, &optr);
	{
	    csp_decl_t d_;

	    csp_load_decl(st, i, &d_);
	    *iptr = *optr = decl_init(&d_, csp_decl_get_cn_init(&d_));
	}
    }
}

// ============================================================
// SETTINGS -- values for things the firmware ALREADY declares: a #param trimmed
// against this motor, a pin moved because this board is wired differently.
//
// A separate store from the eeprom patch because it has a separate LIFETIME.
// The patch is program text belonging to one firmware and is dropped when
// rom_fp moves. A setting belongs to the UNIT, and nothing about it goes back
// into the source, so a reflash must not take it -- see doc/EEPROM.md.
//
// That is what decides the encoding. Surviving a reflash means surviving a
// renumbering of every declaration, so an entry names its target as CHARACTERS
// and resolves it at boot:
//
//   u8 plen | char path[plen] | u8 part | u8 vt | u8 res | value
//
// where `value` is sizeof(value_t) raw bytes, or -- when vt is V_STRING -- a u8
// length followed by that many characters. A string CANNOT be stored as the
// sindex_t it is in a slot: that is a position in a string table the next boot
// rebuilds, and it would point somewhere else or nowhere.
// ============================================================

#define SET_PLEN(p)   ((p)[0])
#define SET_PATH(p)   ((const char*)((p) + 1))
#define SET_PART(p)   ((p)[1 + SET_PLEN(p)])
#define SET_VT(p)     ((p)[2 + SET_PLEN(p)])
#define SET_RES(p)    ((p)[3 + SET_PLEN(p)])
#define SET_VAL(p)    ((p) + 4 + SET_PLEN(p))
#define SET_FIX(plen) (4 + (plen))   // bytes before the value

// Bytes entry `p` occupies. The store is WALKED, not indexed: entries vary in
// length and there are few enough that a scan beats an offset table that would
// have to be kept in step with every edit.
static uint16_t set_len(const uint8_t* p)
{
    uint8_t plen = SET_PLEN(p);
    if (SET_VT(p) == V_STRING)
	return (uint16_t)(SET_FIX(plen) + 1 + SET_VAL(p)[0]);
    return (uint16_t)(SET_FIX(plen) + sizeof(value_t));
}

// Copy a declaration name out of the string table. Returns the length, or 0 for
// a nameless declaration or one that will not fit.
static uint8_t name_chars(csp_rt_t* st, sindex_t pos, char* buf, uint8_t room)
{
    uint8_t len, i;
    if (pos == 0)
	return 0;
    len = csp_str_len(st, pos);
    if ((len == 0) || (len > room))
	return 0;
    for (i = 0; i < len; i++)
	buf[i] = (char)csp_str_char(st, pos, i);
    return len;
}

// The path an entry names: "Kp" for a global, "sys.NodeID" for a member of an
// object. The same text you would type at the prompt -- which is exactly why a
// module member costs nothing extra here. There is no object index to find room
// for in an 8-byte declaration and no new declaration type to invent, because
// the dot is just a character.
static uint8_t set_path(csp_rt_t* st, xindex_t ix, char* buf)
{
    unsigned m = XOBJ(ix);
    uint8_t n = 0, k;

    if (m == XOBJ_CURRENT)
	m = st->cur;
    if ((m != XOBJ_GLOBAL) && (m <= (unsigned)st->ps.nq)) {
	k = name_chars(st, decl(st, INDEX(st->object[m]), name), buf,
		       CSP_SETTINGS_MAX_PATH - 2);
	if (k == 0)
	    return 0;
	n = k;
	buf[n++] = '.';
    }
    k = name_chars(st, decl(st, XIDX(ix), name), buf + n,
		   (uint8_t)(CSP_SETTINGS_MAX_PATH - n));
    return k ? (uint8_t)(n + k) : 0;
}

// What the DECLARATION says this part is -- the value a setting has to differ
// from to be worth storing.
//
// Built by re-seeding a scratch slot through the same setup_*_values the real
// slot went through, rather than by a second switch over the union members. One
// place decides what a declared pin/period/pull-up is, so the two cannot drift.
static int set_declared(csp_rt_t* st, xindex_t ix, csp_part_t part, value_t* vp)
{
    csp_decl_t d;
    value_t ref;

    csp_load_decl(st, XIDX(ix), &d);
    if (part == PART_VAL) {
	if ((csp_decl_get_type(&d) != DECL_CONSTANT) || !csp_decl_get_local(&d))
	    return 0;               // only a #param has a settable value
	*vp = decl_init(&d, csp_decl_get_cn_init(&d));
	return 1;
    }
    ref.u = 0;
    switch (CSP_MASK(csp_decl_get_type(&d), CSP_DECL_TYPE_BITS)) {
    case DECL_DIGITAL: setup_digital_values(&ref, &d); break;
    case DECL_ANALOG:  setup_analog_values(&ref, &d);  break;
    case DECL_TIMER:   setup_timer_values(&ref, &d);   break;
    default: return 0;
    }
    csp_part_get(&ref, (vtype_t)csp_leaf_cfg_vt(st, (index_t)XIDX(ix)), part, vp);
    return 1;
}

// Find the entry for this path+part. Returns its offset, or set_used for "not
// there" -- which is also where an append goes.
static uint16_t set_find(csp_rt_t* st, const char* path, uint8_t plen,
			 csp_part_t part)
{
    uint16_t off = 0;
    while (off < st->set_used) {
	const uint8_t* p = st->settings + off;
	if ((SET_PLEN(p) == plen) && (SET_PART(p) == (uint8_t)part) &&
	    (memcmp(SET_PATH(p), path, plen) == 0))
	    return off;
	off += set_len(p);
    }
    return st->set_used;
}

static void set_remove(csp_rt_t* st, uint16_t off)
{
    uint16_t n;
    if (off >= st->set_used)
	return;
    n = set_len(st->settings + off);
    memmove(st->settings + off, st->settings + off + n,
	    (size_t)(st->set_used - off - n));
    st->set_used -= n;
    st->set_dirty = 1;
}

void csp_settings_clear(csp_rt_t* st)
{
    st->set_used = 0;
    st->set_dirty = 1;
}

// One setting, found by the PATH TEXT alone.
//
// For the one question that has to be answered before the tables that
// csp_settings_resolve needs exist: which image to boot. The store is a flat
// run of length-prefixed records, so a name can be matched with memcmp and
// nothing else -- no declarations, no objects, no string table.
int csp_settings_find(csp_rt_t* st, const char* path, uint8_t plen,
		      csp_setting_t* sp)
{
    int n;

    // ro_memcmp, and `path` is the RODATA side. The store's own path is RAM
    // (it came out of EEPROM); the one being looked for is a literal in flash.
    // On AVR that is memcmp_P, whose SECOND argument is the PROGMEM one -- which
    // is the order these two already had.
    //
    // One caller, and it passes a RODATA literal. If a second one ever passes a
    // RAM string this has to take which-side as an argument rather than assume.
    for (n = 0; csp_settings_get(st, n, sp); n++)
	if ((sp->plen == plen) && (ro_memcmp(sp->path, path, plen) == 0))
	    return 1;
    return 0;
}

// What sys.Boot asks for, out of the settings store, or CSP_BOOT_AUTO.
//
// Called from the boot path BEFORE csp_load_rom: the choice of image has to be
// made before an image is loaded, and csp_settings_apply -- which is what
// normally puts a setting into its declaration -- does not run until
// csp_rt_start, long after. So this reads the same bytes by hand.
void csp_boot_pick(csp_rt_t* st)
{
    // RODATA: eight bytes that were sitting in RAM on a 2K part for no reason.
    // The poison found it (make ro_poison) -- not because the read was wrong on
    // AVR, but because a const string in core code that is NOT in flash is a
    // waste the host cannot see.
    static rochar boot_path[] RODATA = "sys.Boot";
    csp_setting_t s;

    st->boot_want = CSP_BOOT_AUTO;
    if (!csp_settings_find(st, boot_path, sizeof(boot_path) - 1, &s))
	return;
    if (s.vt == V_STRING)
	return;
    if (s.val.u <= 0xFF)
	st->boot_want = (uint8_t)s.val.u;
}

int csp_settings_get(csp_rt_t* st, int n, csp_setting_t* sp)
{
    uint16_t off = 0;
    int k = 0;

    while (off < st->set_used) {
	const uint8_t* p = st->settings + off;
	if (k == n) {
	    sp->path = SET_PATH(p);
	    sp->plen = SET_PLEN(p);
	    sp->part = SET_PART(p);
	    sp->vt   = SET_VT(p);
	    sp->res  = SET_RES(p);
	    sp->str  = NULL;
	    sp->slen = 0;
	    sp->val.u = 0;
	    if (sp->vt == V_STRING) {
		sp->slen = SET_VAL(p)[0];
		sp->str  = (const char*)(SET_VAL(p) + 1);
	    }
	    else
		// memcpy, NOT a cast through value_t*: the value sits at
		// 4 + plen, which is odd for half the paths there are, and an
		// unaligned 32-bit load HardFaults on Cortex-M0.
		memcpy(&sp->val, SET_VAL(p), sizeof(value_t));
	    return 1;
	}
	off += set_len(p);
	k++;
    }
    return 0;
}

// Does this path still name something in the running program? Splits on the
// dot: left of it an object, right of it a member of that object's module.
//
// In csp_rt.c rather than in the compiler because an exec-only firmware has no
// parser and still has to apply its settings at boot.
int csp_settings_resolve(csp_rt_t* st, const csp_setting_t* sp,
			 xindex_t* ixp, index_t* objp)
{
    return csp_name_resolve(st, sp->path, sp->plen, ixp, objp);
}

// The instance is found by name over object[] rather than looked up as a
// declaration: object numbers are what the context needs, and this table is
// the one that has them. An array element is its head's k-th continuation.
int csp_name_resolve(csp_rt_t* st, const char* p, uint8_t len,
		     xindex_t* ixp, index_t* objp)
{
    tstr_t nm;
    index_t ix, base = 0, end = st->ps.nd, obj = 0;
    int dot = -1, br = -1, i;
    uint32_t k = 0;

    for (i = 0; i < (int)len; i++) {
	if (p[i] == '[') { br = i; break; }
	if ((p[i] == '.') && (dot < 0)) dot = i;
    }
    if (br >= 0) {                              // `[digits]' and the end
	for (i = br + 1; (i < (int)len) && (p[i] >= '0') && (p[i] <= '9'); i++)
	    k = k * 10 + (uint32_t)(p[i] - '0');
	if ((i == br + 1) || (i != (int)len - 1) || (p[i] != ']'))
	    return 0;
	len = (uint8_t)br;
    }
    if (dot >= 0) {
	index_t mx;
	for (obj = 1; obj <= st->ps.nq; obj++)
	    if (csp_str_eq(st, decl(st, INDEX(st->object[obj]), name), p, dot))
		break;
	if (obj > st->ps.nq)
	    return 0;
	mx   = get_mq_m(st, st->object[obj]);
	base = (index_t)(INDEX(mx) + 1);
	end  = (index_t)(base + get_md_n(st, mx));
	p   += dot + 1;
	len  = (uint8_t)(len - dot - 1);
    }
    nm.ptr = (char*)p;
    nm.len = len;
    if ((ix = lookup_decl_in(st, &nm, base, end)) == BAD_INDEX)
	return 0;
    ix = INDEX(ix);
    for (; k > 0; k--)
	if ((++ix >= end) || !decl(st, ix, cont))
	    return 0;
    *ixp = MAKE_XINDEX(obj, ix);
    *objp = obj;
    return 1;
}

// What a name may be set and read as: what /state shows, buffers aside. The
// type is the head's -- an array element continues it. Its vtype, or -1. An
// array named whole is not one value: `Red', where `Red[1]' is.
NOINLINE static int name_value_vt(csp_rt_t* st, const char* name,
				  uint8_t nlen, index_t di)
{
    index_t h = di;
    decl_t t;

    if (!memchr(name, '[', nlen) && (di + 1 < st->ps.nd) &&
	decl(st, di + 1, cont))
	return -1;

    while ((h > 0) && decl(st, h, cont))
	h--;
    t = decl(st, h, type);
    if ((t != DECL_VARIABLE) && (t != DECL_DIGITAL) && (t != DECL_ANALOG) &&
	(t != DECL_TIMER) && (t != DECL_FIELD) &&
	!((t == DECL_CONSTANT) && decl(st, h, local)))
	return -1;
    return (t == DECL_TIMER) ? V_TIMER : CSP_MASK(decl(st, h, vt), TYPE_BITS);
}

int csp_name_set(csp_rt_t* st, const char* name, uint8_t nlen, uint8_t kind,
		 uint32_t u, const char* str, uint8_t slen, int apply)
{
    xindex_t ix;
    index_t obj, di;
    value_t v;
    int vt, pos, cur_save;
    index_t cbase_save;

    if (!csp_name_resolve(st, name, nlen, &ix, &obj))
	return -1;
    di = XIDX(ix);
    if ((vt = name_value_vt(st, name, nlen, di)) < 0)
	return -2;
    if ((vt == V_STRING) != (kind == CSP_NV_STRING))
	return -2;
    if (vt == V_FLOAT)
	v.f = (kind == CSP_NV_FLOAT) ? fv_from_ieee(u) : op_CVTIF((ivalue_t)u);
    else if (kind == CSP_NV_FLOAT)
	return -2;
    else
	v.u = u;
    if (!apply)
	return 0;
    if (vt == V_STRING) {
	// lookup first: the same characters set twice are one string
	if ((pos = lookup_string(st, (char*)str, slen)) < 0)
	    pos = new_string(st, (char*)str, slen);
	if (pos < 0)
	    return -3;
	v.s = (sindex_t)pos;
    }
    cur_save = st->cur;
    cbase_save = st->cbase;
    if (obj != 0)
	csp_ctx_set(st, obj);
    csp_set_value(st, MAKE_INDEX(obj ? CURRENT : GLOBAL, di), v);
    st->cur = cur_save;
    st->cbase = cbase_save;
    csp_settings_record(st, ix, PART_VAL, v);
    return 0;
}

int csp_name_get(csp_rt_t* st, const char* name, uint8_t nlen,
		 uint8_t* kind, uint32_t* u)
{
    xindex_t ix;
    index_t obj, di, lx;
    value_t v;
    int vt, cur_save;
    index_t cbase_save;

    if (!csp_name_resolve(st, name, nlen, &ix, &obj))
	return -1;
    di = XIDX(ix);
    if ((vt = name_value_vt(st, name, nlen, di)) < 0)
	return -2;
    cur_save = st->cur;
    cbase_save = st->cbase;
    if (obj != 0)
	csp_ctx_set(st, obj);
    lx = MAKE_INDEX(obj ? CURRENT : GLOBAL, di);
    if (vt == V_TIMER)                          // 1 started, 0 stopped
	v.u = value_get_t_val(csp_dio_slot(st, lx, DIN));
    else
	v = csp_value(st, lx);
    st->cur = cur_save;
    st->cbase = cbase_save;
    switch (vt) {
    case V_FLOAT:    *kind = CSP_NV_FLOAT;    *u = fv_to_ieee(v.f); break;
    case V_STRING:   *kind = CSP_NV_STRING;   *u = (uint32_t)v.s;   break;
    case V_UNSIGNED: *kind = CSP_NV_UNSIGNED; *u = v.u;             break;
    default:         *kind = CSP_NV_INT;      *u = v.u;             break;
    }
    return 0;
}

// Would this entry actually be applied to `ix`?
//
// The boot-time twin of the ERR_PARAM_SHAPE the parser makes when a #param line
// redeclares one: a firmware that widened Kp to :32 gets an entry that still
// says 16, and the declaration wins. Shared with the listing so an entry that
// is stored but REFUSED does not get tagged as if it were in effect.
static int set_applies(csp_rt_t* st, const csp_setting_t* sp, xindex_t ix)
{
    csp_decl_t d;

    if (sp->part != PART_VAL)
	return 1;
    csp_load_decl(st, XIDX(ix), &d);
    return (csp_decl_get_type(&d) == DECL_CONSTANT) && csp_decl_get_local(&d) &&
	   (sp->res == (uint8_t)GET_RES(csp_decl_get_res(&d))) &&
	   (sp->vt == CSP_MASK(csp_decl_get_vt(&d), TYPE_BITS));
}

// What became of this entry: CSP_SET_ORPHAN (no such name any more),
// CSP_SET_REFUSED (the name is there but the shape moved) or CSP_SET_LIVE.
// /settings prints all three -- a stored value that is not in effect and does
// not say so is worse than no store at all.
int csp_settings_status(csp_rt_t* st, const csp_setting_t* sp)
{
    xindex_t ix;
    index_t obj;

    if (!csp_settings_resolve(st, sp, &ix, &obj))
	return CSP_SET_ORPHAN;
    return set_applies(st, sp, ix) ? CSP_SET_LIVE : CSP_SET_REFUSED;
}

// Is declaration `di` overridden by a setting? For the listing, which otherwise
// shows a value that is not the one in effect: /list prints what the SOURCE
// says, and a setting is by definition a value that differs from it.
//
// Compares the resolved declaration index, so a module member answers yes when
// ANY instance of it is overridden -- the listing shows the template, and one
// line cannot say which instance. /settings has the detail.
int csp_settings_covers(csp_rt_t* st, index_t di)
{
    csp_setting_t s;
    int n;

    for (n = 0; csp_settings_get(st, n, &s); n++) {
	xindex_t ix;
	index_t obj;
	if (csp_settings_resolve(st, &s, &ix, &obj) && (XIDX(ix) == di) &&
	    set_applies(st, &s, ix))
	    return 1;
    }
    return 0;
}

// Record what an IMMEDIATE write set. Rules never reach here -- a rule writing
// a config part is the program doing its job, not someone configuring the unit,
// and freezing that into eeprom would restore a value the rule recomputes on
// the next cycle anyway.
int csp_settings_record(csp_rt_t* st, xindex_t ix, csp_part_t part, value_t v)
{
    char path[CSP_SETTINGS_MAX_PATH];
    // Staging for the value on its way to the wire. Sized for a STRING, not for
    // a value_t: a string setting is stored as characters, and cutting it to
    // sizeof(value_t) turned "Node2" into "Node".
    uint8_t plen, vt, res, buf[CSP_SETTINGS_MAX_STR + 1];
    uint8_t vlen;
    uint16_t off, need;
    value_t dv;
    csp_decl_t d;

    if (!CSP_PART_IS_CFG(part) && (part != PART_VAL))
	return 0;
    if (!set_declared(st, ix, part, &dv))
	return 0;               // not a param, not a config part of this type
    if ((plen = set_path(st, ix, path)) == 0)
	return 0;

    csp_load_decl(st, XIDX(ix), &d);
    vt  = (part == PART_VAL) ? CSP_MASK(csp_decl_get_vt(&d), TYPE_BITS) : V_UNSIGNED;
    res = (uint8_t)GET_RES(csp_decl_get_res(&d));

    if (vt == V_STRING) {
	uint8_t n = (v.s == 0) ? 0 : csp_str_len(st, v.s);
	uint8_t j;
	if (n > CSP_SETTINGS_MAX_STR) {
	    csp_set_error(st, ERR_STRING_SPACE_EXHUSTED);
	    return -1;               // refuse, rather than store half a name
	}
	// A string setting stores CHARACTERS. v.s is a position in a table the
	// next boot rebuilds from the source, so the position itself is
	// meaningless once the firmware changes.
	buf[0] = n;
	for (j = 0; j < n; j++)
	    buf[1+j] = csp_str_char(st, v.s, j);
	vlen = (uint8_t)(1 + n);
    }
    else {
	memcpy(buf, &v, sizeof(value_t));
	vlen = sizeof(value_t);
    }

    off = set_find(st, path, plen, part);

    // A value equal to the declaration is not a setting. Storing it would fill
    // the store with no-ops, and -- worse -- the day the default changes in the
    // source it would be silently shadowed by an entry that matched it once.
    if (vt == V_STRING) {
	// Compared as CHARACTERS. The two positions differ even for identical
	// text -- a declaration name is installed without a lookup -- so
	// dv.s == v.s would almost never be true and every string setting would
	// be stored, including one that restores the declared name.
	uint8_t dn = (dv.s == 0) ? 0 : csp_str_len(st, dv.s);
	uint8_t j;
	if (dn == buf[0]) {
	    for (j = 0; j < dn; j++)
		if (csp_str_char(st, dv.s, j) != buf[1+j])
		    break;
	    if (j == dn) {
		set_remove(st, off);
		return 0;
	    }
	}
    }
    else if (dv.u == v.u) {
	set_remove(st, off);
	return 0;
    }

    if (off < st->set_used)
	set_remove(st, off);
    need = (uint16_t)(SET_FIX(plen) + vlen);
    if ((uint32_t)st->set_used + need > CSP_SETTINGS_BYTES) {
	csp_set_error(st, ERR_CANNOT_SAVE);
	return -1;
    }
    {
	uint8_t* p = st->settings + st->set_used;
	p[0] = plen;
	memcpy(p + 1, path, plen);
	p[1 + plen] = (uint8_t)part;
	p[2 + plen] = vt;
	p[3 + plen] = res;
	memcpy(p + SET_FIX(plen), buf, vlen);
	st->set_used += need;
	st->set_dirty = 1;
    }
    return 1;
}

// Lay the store over the declarations.
//
// Called from csp_rt_start, so it lands BEFORE csp_setup configures any
// hardware. That ordering is the whole reason a setting is not an `#in INIT`
// rule: an INIT block runs at the END of the first cycle, by which time setup
// has already driven the pin the declaration named.
void csp_settings_apply(csp_rt_t* st)
{
    csp_setting_t s;
    int n;

    for (n = 0; csp_settings_get(st, n, &s); n++) {
	xindex_t ix;
	index_t obj;
	value_t v;
	int cur_save;
	index_t cbase_save;

	// An orphan -- the name was removed or renamed in the firmware now
	// flashed. Kept, not applied: the next firmware may reintroduce it, and
	// a calibration is expensive to recreate. /settings shows it.
	if (!csp_settings_resolve(st, &s, &ix, &obj))
	    continue;
	if (!set_applies(st, &s, ix))
	    continue;

	if (s.vt == V_STRING) {
	    // lookup_string FIRST. csp_rt_start reruns on every rebuild, and a
	    // bare new_string would push another copy of the same characters into
	    // the table each time -- a leak that grows with the number of edits,
	    // not with the number of settings.
	    int pos = lookup_string(st, (char*)s.str, s.slen);
	    if (pos < 0)
		pos = new_string(st, (char*)s.str, s.slen);
	    if (pos < 0)
		continue;           // no string room: leave the declared value
	    v.s = (sindex_t)pos;
	}
	else
	    v = s.val;

	cur_save = st->cur;
	cbase_save = st->cbase;
	if (obj != 0)
	    csp_ctx_set(st, obj);
	{
	    index_t lx = MAKE_INDEX(obj ? CURRENT : GLOBAL, XIDX(ix));
	    if (s.part == PART_VAL) {
		// The slots directly, as apply_param_overrides does. A plain
		// integer slot has no PART_VAL row in the layout table, so
		// csp_dio_set_part would find r == 0 and write nothing at all.
		value_t* iptr;
		value_t* optr;
		if (csp_dio_slots(st, lx, &iptr, &optr) == 0)
		    *iptr = *optr = v;
	    }
	    else {
		// Both halves of the transaction. A config part written only to
		// DOUT would be read back from a DIN still holding the declared
		// value.
		csp_dio_set_part(st, lx, v, (csp_part_t)s.part, DOUT);
		csp_dio_set_part(st, lx, v, (csp_part_t)s.part, DIN);
	    }
	}
	st->cur = cur_save;
	st->cbase = cbase_save;
    }
}

int csp_rt_start(csp_rt_t* st)
{
    int i;
    int offs;
    int in_module = 0;
    // value_t* iptr;
    // value_t* optr;
    csp_estimate_t e;

    // Not started until the tables below exist. Cleared HERE, not only in the
    // failure path: a rebuild that runs out of arena used to leave `started` at
    // 1 from the previous successful layout, and csp_cycle's guard then let the
    // next cycle run against NULL view/heap pointers. `#buffer B:1023` twice on
    // a mega segfaulted in state_advance for exactly that reason.
    st->started = 0;

    // Size every derived table to what this program actually declares
    // (csp_estimate, no prior setup) -- nothing here is a MAX_* reservation.
    // Freed+reallocated on every rebuild; the fill below stays within these.
    // rt_start reruns on any decl add (see csp_process_persistent) so view_cap
    // always covers max st_index.
    {
	size_t hbytes, lbytes;
	// Which locals are watched decides which share the frame, and that
	// decides the sizes -- so the scan comes first. Without its bitset no
	// local shares, and the estimate below agrees.
	st->lwatch = (set_group_t*)csp_mid_alloc(st,
		      (size_t)BITSET_GROUPS(st->ps.nd ? st->ps.nd : 1) * sizeof(set_group_t));
	if (st->lwatch)
	    local_watch_scan(st);
	csp_estimate(st, &e);
	// The DIN/DOUT transaction halves are ONE block: heap[DOUT] points at the
	// second half. 8-aligned so a buffer at the same hp offset is equally
	// aligned in both halves.
	hbytes = CSP_A8(e.heap ? e.heap : 8);
	lbytes = CSP_A8(e.lheap);
	// Caps cleared BEFORE the allocations, not in the failure path. Any exit
	// from here on then leaves cap and pointer agreeing, and the five stores
	// exist once instead of once per path.
	st->heap[DOUT] = st->lheap = NULL;
	st->view_cap = 0; st->buf_cap = 0; st->heap_cap = 0; st->lheap_cap = 0;
	st->io_cap = 0; st->timer_cap = 0;
	st->obj_cap = 0; st->mod_cap = 0;
	// csp_mid_alloc already records a failed request in mid_full, so the six
	// pointers do not each need testing -- one flag answers for all of them.
	// Cleared here rather than trusted from csp_mid_reset: rt_start can be
	// called on its own (see csp_eeprom_load), and then the flag would be
	// whatever the previous layout left behind.
	st->mid_full = 0;
	// All of these come out of the middle, already zeroed. Nothing to free: the
	// next csp_rebuild resets the cursor and lays the region out again.
	st->view  = (csp_view_t*)csp_mid_alloc(st, (size_t)e.nleaf * sizeof(csp_view_t));
	st->dset  = (set_group_t*)csp_mid_alloc(st,
		     (size_t)BITSET_GROUPS(e.nleaf ? e.nleaf : 1) * sizeof(set_group_t));
	st->eset  = (set_group_t*)csp_mid_alloc(st,
		     (size_t)BITSET_GROUPS(e.nleaf ? e.nleaf : 1) * sizeof(set_group_t));
	st->cset  = (set_group_t*)csp_mid_alloc(st,
		     (size_t)BITSET_GROUPS(e.nleaf ? e.nleaf : 1) * sizeof(set_group_t));
	st->buf   = (csp_buf_t*)csp_mid_alloc(st, (size_t)e.nbuf * sizeof(csp_buf_t));
	st->heap[DIN] = (uint8_t*)csp_mid_alloc(st, 2 * hbytes + lbytes);
	st->io     = (index_t*)csp_mid_alloc(st, (size_t)e.nio * sizeof(index_t));
	st->io_obj = (uint8_t*)csp_mid_alloc(st, (size_t)e.nio);
	st->timer  = (index_t*)csp_mid_alloc(st, (size_t)e.nt * sizeof(index_t));
	st->timer_obj = (uint8_t*)csp_mid_alloc(st, (size_t)e.nt);
	// +1: object numbers are 1-based, slot 0 is the global base (offs[0] == 0).
	st->offs   = (index_t*)csp_mid_alloc(st, (size_t)(e.nobj+1) * sizeof(index_t));
	st->object = (index_t*)csp_mid_alloc(st, (size_t)(e.nobj+1) * sizeof(index_t));
	st->module = (index_t*)csp_mid_alloc(st, (size_t)e.nm * sizeof(index_t));
	if (st->mid_full) {
	    // Bytes, not counts: the arena could not hold the derived tables.
	    csp_set_error(st, ERR_OUT_OF_MEMORY);
	    return -1;              // caps are already zero -- see above
	}
	st->heap[DOUT] = st->heap[DIN] + hbytes;   // second half of the same block
	st->lheap = st->heap[DIN] + 2 * hbytes;    // and DLOCAL after both
	st->view_cap = e.nleaf;
	st->buf_cap  = e.nbuf;
	st->heap_cap = e.heap;
	st->lheap_cap = e.lheap;
	st->io_cap   = e.nio;
	st->timer_cap = e.nt;
	st->obj_cap  = e.nobj + 1;
	st->mod_cap  = e.nm;
    }

#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    if (st->es.pending_cap) {          // drop any work left from a previous build
	uint32_t g = BITSET_GROUPS(st->es.pending_cap) * sizeof(set_group_t);
	memset(st->es.pending[0], 0, g);
	memset(st->es.pending[1], 0, g);
	st->es.gen = 0;
    }
#endif
    // SAFE state: unwind any runtime accumulators so /clear, /reset and a
    // post-parse rebuild all land on a coherent baseline (like boot's memset).
    st->esp = 0;              // drop half-run OP_NEW/OP_LEAVE call stack
    st->cur = 0;              // back to the global module
    memset(st->dset, 0, BITSET_GROUPS(st->view_cap) * sizeof(set_group_t));    // no stale dirty leaves survive into the rebuild
    memset(st->eset, 0, BITSET_GROUPS(st->view_cap) * sizeof(set_group_t));
    memset(st->cset, 0, BITSET_GROUPS(st->view_cap) * sizeof(set_group_t));
    st->es.anye = 0;
    st->nt = 0;
    st->nio = 0;
    st->nm = 0;
    st->nbuf = 0;
    st->nroute = 0;
    st->lhp = e.lframe;  // own local slots after the shared frame
    st->lframe = e.lframe;
    st->lfp = 0xffff;    // Main's locals never use it
    st->hp = 0;      // the heap cursor is no longer derivable from buf[nbuf-1]
    st->ps.nq = 0;   // rebuilt from DECL_OBJECT below (parse-time table is not
		     // restored from ROM); idempotent for a freshly parsed program

    // (view/dset/heap were allocated + zeroed above; setup_* fills view below.)

    for (i = 0; i < st->ps.nd; i++) {
	index_t ix = MAKE_INDEX(0,i);
	csp_decl_t d;   // one read per declaration
	csp_load_decl(st, i, &d);
	switch(csp_decl_get_type(&d)) {
	case DECL_MODULE:
	    in_module=1;
	    if (st->nm < st->mod_cap)
		st->module[st->nm++] = ix;
	    break;
	case DECL_END:
	    in_module = 0;
	    break;
	case DECL_OBJECT:
	    // Rebuild the object slot table (1-based, decl order == parse order),
	    // so ROM-baked objects get per-object storage and list with their real
	    // names. Per-object value init still happens after offs[] is allocated.
	    // Numbered here, NOT read from the declaration's mq.m: this walk visits
	    // the objects in the same order the parser created them, so the two
	    // agree -- and this is the side that also has to work for a ROM image,
	    // where no parser ever ran.
	    if (st->ps.nq + 1 < st->obj_cap)
		st->object[++st->ps.nq] = ix;
	    break;
	case DECL_VIEW: {
	    // synthetic Buf[a..b] view: translate to a HEAP view into the
	    // parent buffer (already set up, since it has a lower index)
	    csp_view_t* pv = &st->view[csp_decl_get_ca_id(&d)];
	    setup_view_values(&st->view[st_index(st, ix)], csp_decl_get_vt(&d),
			      csp_view_get_buf(pv), &d);
	    break;
	}
	case DECL_VARIABLE:
	case DECL_CONSTANT:
	case DECL_TIMER:
	case DECL_DIGITAL:
	case DECL_ANALOG:
	case DECL_FIELD:
	case DECL_BUFFER:
	    if (!in_module) {
		if (setup_decl(st, ix, &d) < 0)
		    return -1;
	    }
	    break;
	default:
	    break;
	}
    }
    // allocate object 1..nq storage
    //
    // A member's leaf is offs[m] + its DECLARATION index (st_index), and a
    // module's members start at base = INDEX(mx) + 1, so object m's leaves are
    // [offs[m] + base, offs[m] + base + dn). offs is set so that range is the
    // next free one, `top`. It used to be a running sum of dn, which put each
    // object `base` further along -- and an instance of an EARLIER module
    // placed after one of a later module landed on top of it: p2.Hits and
    // q1.In were one leaf (tests/unit/local_frame).
    offs = st->ps.nd;                    // top: one past the last leaf in use
    for (i = 0; i < st->ps.nq; i++) {
	int m = i+1;
	index_t ix = st->object[m];
	index_t mx = get_mq_m(st, ix);   // get module
	ivalue_t dn = get_md_n(st, mx);  // number of decl elements
	st->offs[m] = (index_t)(offs - (INDEX(mx) + 1));
	offs += dn;
	if (offs > MAX_DECLS) {
	    // when objects are included
	    csp_set_error(st, ERR_TOO_MANY_DECLARATIONS);
	    return -1;
	}
    }
    // init per-object data (after offs[] is set)
    for (i = 0; i < st->ps.nq; i++) {
	int m = i+1;
	int j;
	index_t ix = st->object[m];
	index_t mx = get_mq_m(st, ix);   // get module
	ivalue_t dn = get_md_n(st, mx);  // number of decl elements
	int base = INDEX(mx)+1;

	// Set up the object context the way OP_NEW would, so a member is
	// addressed CURRENT-relative: an encoded index carries a selector, not an
	// object number, and setup_decl/parent_leaf read st->cur to learn which
	// instance they are building.
	st->cur   = m;
	st->cbase = st->offs[m];
	// Every instance lays its locals out from the start of the frame.
	st->lfp = module_nests(st, mx) ? 0xffff : 0;

	for (j = 0; j < dn; j++) {
	    int dj = base + j;         // decl index
	    index_t fx = MAKE_INDEX(CURRENT, dj); // field index
	    csp_decl_t d;   // one read per member
	    csp_load_decl(st, dj, &d);
#ifdef DEBUG
	    DBG("init OBJECT %s, FIELD %s[%d]\n",
		decl_name(st, ix), decl_name(st, fx), dj);
#endif
	    switch (csp_decl_get_type(&d)) {
		// VIEW?
	    case DECL_VARIABLE:
	    case DECL_CONSTANT:
	    case DECL_TIMER:
	    case DECL_DIGITAL:
	    case DECL_ANALOG:
	    case DECL_BUFFER:
	    case DECL_FIELD:
		if (setup_decl(st, fx, &d) < 0)
		    return -1;
		break;
		
	    default:
		break;
	    }
	}
    }
    // After every buffer exists -- a route names two of them, and `owner` is
    // what ties a declaration to its buffer.
    if (setup_routes(st) < 0)
	return -1;
    apply_param_overrides(st);
    // After the patch overrides -- a setting is the unit's word on a value, and
    // it is the last one. Before csp_setup, which the platform main calls next:
    // a re-pinned output must never be configured on the pin the source named.
    csp_settings_apply(st);
    ep_bind(st);
    sys_publish(st);
    st->cur   = 0;     // back to global before anything executes
    st->cbase = 0;
    st->cycle = 0;  // init trace shows cycle 0
    st->started = 1;   // leaves allocated + set up; value ops are now valid
    return 0;
}

int csp_set_reactive(csp_rt_t* st, int onoff)
{
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    if (st->reactive != (unsigned)(onoff != 0))
	st->edited = 1;     // the local layout depends on it: rebuild
    st->reactive = onoff;
    return 0;
#endif
    return -1;
}

int csp_set_latch(csp_rt_t* st, int onoff)
{
    int old_value = st->latch;
    st->latch = onoff;
    return old_value;
}

// Common timer input (called from cs_input)

// --- interrupts ---------------------------------------------------------------
//
// RULES NEVER RUN IN INTERRUPT CONTEXT. The arena is not re-entrant, so an ISR
// does exactly one thing -- OR its bit into a pending word -- and the cycle
// reads that word once, here, the way csp_input_timer reads the clock. A rule
// guarded by `Drdy.fired` then runs in ordinary rule context, one cycle after
// the edge, exactly as `timeout(T)` does.
//
// NO event[] LIST. An interrupt source is an io[] entry whose declaration
// carries an irq, and io[] is walked every cycle anyway -- so a source's SLOT is
// its position among those entries, and csp_setup_events and csp_input_event
// agree because both walk io[] the same way. One list less to size, allocate,
// and keep in step across a rebuild.

// The trigger this entry carries, IRQ_NONE when it is not a source. ONE
// definition, because the setup pass and the sweep must agree on exactly which
// entries count -- if they disagreed, every slot after the first difference
// would deal an edge to the wrong pin.
static trigger_t io_trigger(csp_rt_t* st, index_t ix)
{
    int i = INDEX(ix);
    switch (decl(st, i, type)) {
    case DECL_DIGITAL: return (trigger_t) decl(st, i, di_irq);
    case DECL_ANALOG:  return (trigger_t) decl(st, i, an_irq);
    default: return IRQ_NONE;
    }
}

// Arm every declared source. Called from csp_setup AFTER the pins are
// configured: arming an interrupt on a pin still at its reset default arms it
// on whatever the pin happened to be.
//
// A source the board REFUSES keeps its slot -- with its bit clear in irq_hw, so
// it never fires. Dropping it instead would renumber every source after it, and
// the numbering is the only thing tying a bit in the pending word to a pin.
// The pin's level right now, from the INPUT half -- the same half a rule reads.
// Digital only: an analog reading has no level, and `ready` on one means the
// converter finished, which software cannot see.
static int io_level(csp_rt_t* st, index_t ix)
{
    value_t* v = csp_dio_slot(st, ix, DIN);
    return (int) value_get_d_val(v);
}

void csp_setup_events(csp_rt_t* st)
{
    int i;
    uint8_t slot = 0;

    st->irq_hw = 0;
    st->irq_sw = 0;
    st->irq_lvl = 0;
    for (i = 0; i < st->nio; i++) {
	index_t ix = csp_io_at(st, i);
	trigger_t trig = io_trigger(st, ix);

	if (trig == IRQ_NONE)
	    continue;
	if (slot >= CSP_MAX_EVENTS) {
	    if (csp_set_error(st, ERR_TOO_MANY_EVENTS))
		csp_set_err_arg_int(st, 0, CSP_MAX_EVENTS);
	    break;
	}
	if (csp_board_irq_attach(st, ix, trig, slot) == 0)
	    st->irq_hw |= ((uint32_t)1 << slot);
	else if ((decl(st, INDEX(ix), type) == DECL_DIGITAL) &&
		 (trig != IRQ_READY)) {
	    // SOFTWARE FALLBACK. The silicon cannot arm this one, so the sweep
	    // compares its level between cycles instead. That is what
	    // `rising(X)` does in the language, and saying it in the declaration
	    // means the same program moves to a board that CAN arm it without a
	    // line changing -- which is most of what a portable pin spec is for.
	    st->irq_sw |= ((uint32_t)1 << slot);
	    // THE LEVEL AT SETUP IS THE BASELINE. Without it a pin that starts
	    // high reports a rising edge on the first cycle -- an edge that never
	    // happened, delivered before the program has run once.
	    if (io_level(st, ix))
		st->irq_lvl |= ((uint32_t)1 << slot);
	}
	slot++;
    }
    st->ne = slot;
    csp_ctx_reset(st);
}

// The slot a declaration was given, or -1 when it is not an interrupt source.
// Walks io[] the same way csp_setup_events did, which is what makes the answer
// the same -- and is why the numbering is not stored anywhere.
int csp_event_slot(csp_rt_t* st, index_t ix)
{
    int i;
    uint8_t slot = 0;

    for (i = 0; i < st->nio; i++) {
	index_t e = csp_io_at(st, i);
	if (io_trigger(st, e) == IRQ_NONE)
	    continue;
	if (e == ix) {
	    csp_ctx_reset(st);
	    return slot;
	}
	slot++;
    }
    csp_ctx_reset(st);
    return -1;
}

// One cycle: clear last cycle's `fired`, deal this cycle's pending bits out,
// and wake the rules that read them.
//
// `fired` lives in a different bit of the two layouts (dvalue_t's top bit,
// avalue_t's spare one), so this goes through csp_dio_set_part rather than
// naming a union arm -- the same table `Drdy.fired` is read through, so the
// writer and the reader cannot drift apart.
void csp_input_event(csp_rt_t* st)
{
    uint32_t pend;
    uint8_t slot = 0;
    int i;

    if (st->ne == 0)
	return;
    // Masked with irq_hw: a source the board refused must never appear to fire,
    // whatever a backend leaves in the word.
    pend = csp_board_irq_take(st) & st->irq_hw;
    for (i = 0; i < st->nio; i++) {
	index_t ix = csp_io_at(st, i);
	trigger_t trig = io_trigger(st, ix);
	uint32_t bit;
	value_t v;

	if (trig == IRQ_NONE)
	    continue;
	bit = (uint32_t)1 << slot;
	if (st->irq_sw & bit) {
	    // Software: the edge is the difference between the level now and
	    // the level at the last sweep. A level trigger is not an edge at
	    // all -- it holds for as long as the pin does.
	    int now = io_level(st, ix);
	    int was = (st->irq_lvl >> slot) & 1;
	    int fire = 0;
	    switch (trig) {
	    case IRQ_RISING:  fire = (now && !was); break;
	    case IRQ_FALLING: fire = (!now && was); break;
	    case IRQ_BOTH:    fire = (now != was);  break;
	    case IRQ_HIGH:    fire = now;           break;
	    case IRQ_LOW:     fire = !now;          break;
	    default: break;
	    }
	    if (now) st->irq_lvl |= bit;
	    else     st->irq_lvl &= ~bit;
	    v.u = (uvalue_t)(fire ? 1 : 0);
	}
	else
	    v.u = (pend >> slot) & 1;
	// DOUT ONLY, MARKED DIRTY, and this is the difference from
	// csp_input_timer.
	//
	// A timer's `fired` stands alone -- there is no second value that has to
	// agree with it. A PIN has one: the level the edge produced, which
	// csp_board_digital_input writes to DOUT and which a rule therefore sees
	// after the commit. Writing `fired` to DIN as well put it one cycle AHEAD
	// of that level, so `println(... Term)` on a falling edge printed the
	// level from BEFORE the edge -- 1 where /state said 0.
	//
	// Through DOUT both travel together: the rule that sees `.fired` sees the
	// level that caused it. Seen first on a BridgeZone, where the pin is read
	// from hardware; on the host the two happened to line up because
	// csp_input reads no pins at all.
	{
	    value_t was;
	    csp_dio_get_part(st, ix, &was, PART_FIRED, DOUT);
	    if (was.u != v.u) {
		csp_dio_set_part(st, ix, v, PART_FIRED, DOUT);
		// csp_commit copies only what is MARKED -- csp_dio_set_part
		// writes the slot but records nothing, so without this the bit
		// sat in DOUT and no rule ever saw it. Marked only on a CHANGE,
		// or every source would dirty its leaf every cycle and the
		// commit would copy the lot.
		bitset_set(st->dset, st_index(st, ix));
		st->es.anyd = CSP_TRUE;
	    }
	}
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
	if (v.u && st->reactive)
	    csp_enq_elist(st, ix);
#endif
	slot++;
    }
    csp_ctx_reset(st);
}

void csp_input_timer(csp_rt_t* st)
{
    int i;
    uvalue_t now_ms;

    now_ms = csp_time_ms();
    for (i = 0; i < st->nt; i++) {
	index_t ix = csp_timer_at(st, i);
	value_t* iptr;
	value_t* optr;

	csp_dio_slots(st, ix, &iptr, &optr);
	value_set_t_fired(iptr, 0);
	value_set_t_fired(optr, 0);
	// tx value: 0=stopped, >0=running (start_time+1)
	if (value_get_t_running(iptr)) {
	    // The start-time slot is the next declaration, in the same object --
	    // and "same object" is now just the selector bit riding along, so
	    // plain +1 says it. It used to need MAKE_INDEX(OBJ(ix), INDEX(ix+1))
	    // to keep the object field from being carried into by the increment.
	    index_t tx = ix + 1;
	    value_t* txptr = csp_dio_slot(st, tx, DIN);
	    uvalue_t t0 = txptr->u;
	    if ((now_ms - t0) >= value_get_t_period(iptr)) {
		value_set_t_running(iptr, 0);  // not running
		value_set_t_running(optr, 0);
		value_set_t_val(optr, 0);      // off
		value_set_t_val(iptr, 0);      // off
		value_set_t_fired(optr, 1);    // fired
		value_set_t_fired(iptr, 1);    // fired
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
		if (st->reactive) {
		    csp_enq_elist(st, ix);
		}
#endif
	    }
	}
    }
    csp_ctx_reset(st);
}

// Expect current value to be in din (after commit)
void csp_output_timer(csp_rt_t* st)
{
    int i;
    uint32_t now_ms;
    uint32_t wait_ms = NOTIMEOUT;

    now_ms = csp_time_ms();
    for (i = 0; i < st->nt; ++i) {
	index_t ix = csp_timer_at(st, i);
	// The timer's start-time slot: an ordinary variable at the next decl
	// index, in the same object. Computed once -- the stopped branch used to
	// declare a second `tx` that shadowed this one with the same expression.
	index_t tx = ix + 1;
	value_t* iptr;
	value_t* optr;

	csp_dio_slots(st, ix, &iptr, &optr);

	// Written this cycle: `T = 1' starts it over from now, running or not,
	// and `T = 0' stops it. A restart is a stop and then the start below.
	if (value_get_t_req(iptr)) {
	    value_set_t_req(iptr, 0);
	    value_set_t_req(optr, 0);
	    value_set_t_running(iptr, 0);
	    value_set_t_running(optr, 0);
	}
	if (value_get_t_running(iptr)) {
	    // running - calculate wait time (take minimum)
	    uvalue_t t0 = csp_dio_slot(st, tx, DIN)->u;
	    uvalue_t period = value_get_t_period(iptr);
	    uint32_t dt = (now_ms - t0);
	    uint32_t w = (dt >= period) ? 0 : (period - dt);
	    if (w < wait_ms)
		wait_ms = w;
	}
	else if (value_get_t_val(iptr)) {
	    // stopped, and a start was requested -- or declared, `= 1'
	    uvalue_t period = value_get_t_period(iptr);

	    value_set_t_running(iptr, 1);  // running
	    value_set_t_running(optr, 1);
	    // `fired' is NOT cleared here: csp_input_timer clears it before the
	    // next cycle's rules, and until then it says that timeout(T) held in
	    // the cycle just run -- which is what /dump state tells a host. A
	    // timer restarted on its own timeout (`T = 1 ? timeout(T)') used to
	    // come out of the cycle that fired it as not fired.

	    csp_dio_slots(st, tx, &iptr, &optr);
	    iptr->u = optr->u = now_ms;

	    if (period < wait_ms)
		wait_ms = period;
	}
    }
    csp_ctx_reset(st);
    st->es.wait_ms = wait_ms;
}
