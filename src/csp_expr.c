/*
 *  format and output expressions from csp code
 */
#include "csp_expr.h"
#include "csp_strings.h"
#include "csp_tok.h"   // the operator table, through its accessors
#include "csp_print.h"

#define MAX_STRPTRS 64
#define MAX_BODY 16
#define PRINT_STACK 16
#define STRREF(i)  (0x80|(i))
#define IS_REF(x)  ((x) & 0x80)
#define REF_IDX(x) ((x) & 0x7f)

typedef struct {
    uint8_t pos;
    uint8_t buf[MAX_EXPRBUF];
    uint8_t nstrptrs;
    uint8_t* strptrs[MAX_STRPTRS];
    uint8_t strlens[MAX_STRPTRS];   // length of strptrs[i]
    bitset_decl(strflags, MAX_STRPTRS);   // RODATA or not
    //
    uint8_t prio[MAX_REGS];
    uint8_t reg[MAX_REGS];    // INDEX!
    uint8_t arg[MAX_ARGS];    // INDEX
    // Raw immediate carried alongside the rendered register/arg. An index passed
    // to a function (timeout(T), changed(X)) reaches us as an LI/LIU immediate,
    // and we need the VALUE back to name the variable. Recovering it by parsing
    // the rendered string cannot work: OP_LI renders signed decimal ("-2035") and
    // OP_LIU renders hex ("0xF80D"), and neither survives a decimal atoi. Keep
    // the number instead of re-reading the text.
    uint16_t regi[MAX_REGS];
    uint16_t argi[MAX_ARGS];
    // body side-effects list
    uint8_t nbody;
    uint8_t body[MAX_BODY];   // strptrs indices
    // Object named by a preceding OP_SETO, consumed by the next variable the
    // walk renders -- the same one-shot the runtime uses. 0 = none, so a
    // CURRENT-relative index lists bare (it is a member of the module body
    // being listed) and only a NAMED object gets its `obj.` prefix back.
    uint8_t seto;
    // Subscript named by a preceding OP_SETOX, consumed the same way: the index
    // expression is already interned by the instructions that computed it, so
    // what goes between the brackets is that register's rendered string.
    uint8_t has_setox;
    uint8_t setox;            // strptr index of the subscript expression
} csp_exprbuf_t;

// mapping from opcode => token number
const uint8_t op_tok[] RODATA = {
    [OP_ADD] = PLUS,
    [OP_SUB] = MINUS,
    [OP_MUL] = ASTERISK,
    [OP_DIV] = SLASH,
    [OP_REM] = PERCENT,
    [OP_SLA] = LTLT,
    [OP_SRA] = GTGT,
    [OP_BAND] = AMP,
    [OP_BOR] = BAR,
    [OP_BXOR] = CIRC,
    [OP_AND] = AMPAMP,
    [OP_OR] = BARBAR,
    [OP_EQ] = EQ,
    [OP_LT] = LT,
    [OP_LTE] = LTEQ,
    [OP_EQEQ] = EQEQ,
    [OP_NEQ] = NEQ,
    [OP_BNOT] = TILDE,
    [OP_NEG] = MINUS1,
    [OP_MOV] = PLUS1,
    [OP_NOT] = EXCLAMATION,
    [OP_CVTIF] = NONE,
    [OP_CVTFI] = NONE,
    [OP_FNEG] = MINUS1,
    [OP_FMOV] = PLUS1,
    [OP_FADD] = PLUS,
    [OP_FSUB] = MINUS,
    [OP_FMUL] = ASTERISK,
    [OP_FDIV] = SLASH,
    [OP_FLT] = LT,
    [OP_FLTE] = LTEQ,
    [OP_FEQEQ] = EQEQ,
    [OP_FNEQ] = NEQ,
    [OP_ENTER] = NONE,
    [OP_LEAVE] = NONE,
    [OP_NEW]   = NONE,
    [OP_LI]    = NONE,
    [OP_LIU]   = NONE,
    [OP_LIH]   = NONE,
    [OP_LIFH]  = NONE,
    [OP_ARG]   = NONE,
    [OP_ST]    = NONE,
    [OP_STP]   = NONE,
    [OP_STIMP] = NONE,
    [OP_TMO]   = NONE,
    [OP_CHG]   = NONE,
    [OP_STI]   = NONE,
    [OP_INSTATE] = NONE,
    [OP_NINSTATE] = NONE,
    [OP_SETO] = NONE,
    [OP_SETOX] = NONE,
    [OP_LD]    = NONE,
    [OP_LDP]   = NONE,
    [OP_CALL]  = NONE,
    [OP_RULE]  = NONE,
    [OP_NEXT]  = NONE,
    [OP_NOP]   = NONE,
};

static void exprbuf_init(csp_exprbuf_t* bp)
{
    bp->pos = 0;
    bp->nstrptrs = 0;
    bp->nbody = 0;
    bp->seto = 0;
    bp->has_setox = 0;
}

// return current pointer
static uint8_t* exprbuf_ptr(csp_exprbuf_t* bp)
{
    return bp->buf + bp->pos;
}

// return length given start pointer
static uint8_t exprbuf_len(csp_exprbuf_t* bp, uint8_t* ptr0)
{
    return (bp->buf + bp->pos) - ptr0;
}

#if 0
// pre-allocate len bytes
static uint8_t* exprbuf_alloc(csp_exprbuf_t* bp, int len)
{
    uint8_t* ptr = bp->buf + bp->pos;
    bp->pos += len;
    return ptr;
}
#endif

// print expresssion r must be a index or tagged index
void exprbuf_print(csp_exprbuf_t* bp, unsigned idx)
{
    typedef struct { unsigned char *p; unsigned char *end; } frame_t;
    frame_t stack[PRINT_STACK];
    int top = 0;

    stack[top].p = bp->strptrs[REF_IDX(idx)];
    stack[top].end = stack[top].p + bp->strlens[REF_IDX(idx)];
    top++;

    while (top > 0) {
        frame_t *sp = &stack[--top];
        while (sp->p < sp->end) {
            unsigned char b = *sp->p++;
            if (IS_REF(b)) {
                if (sp->p < sp->end)
                    stack[top++] = *sp;
                stack[top].p   = bp->strptrs[REF_IDX(b)];
                stack[top].end = stack[top].p + bp->strlens[REF_IDX(b)];
                top++;
                goto next_frame;
            }
#ifdef __AVR__
            // pgm_read_byte om romflag satt — hanteras i strentry
#endif
	    csp_print_char(b);
        }
        continue;
next_frame:;
    }
}

// return strptrs index
static uint8_t exprbuf_intern(csp_exprbuf_t* bp, uint8_t* ptr, uint8_t len)
{
    int i;
    int n = bp->nstrptrs;
    for (i = 0; i < n; i++) {
	// fixme check same memspace (AVR)
	if ((bp->strptrs[i] == ptr) && (bp->strlens[i] == len))
	    return i;
	// optimise string extension?
    }
    bp->strptrs[n] = ptr;
    bp->strlens[n] = len;
    bp->nstrptrs++;
    return n;
}

static void exprbuf_char(csp_exprbuf_t* bp, char c)
{
    bp->buf[bp->pos++] = c;
}

static void exprbuf_strref(csp_exprbuf_t* bp, uint8_t ix)
{
    bp->buf[bp->pos++] = STRREF(ix);
}

// exprbuf_str -- a plain RAM string -- is GONE. Its only three callers passed
// LITERALS (`..`, `<-`, `==`), and a literal in core code sits in a different
// address space on a target, so walking it with *s++ read the wrong one. Two
// exprbuf_char calls need no string at all.
//
// If a string ever does need to go in, exprbuf_rostr below is the one that
// reads it correctly -- the same pairing as csp_print_just / csp_print_rojust,
// and the same trap: a `const char*` parameter hides which space it came from.

// append a nul-terminated RODATA string (operator/keyword names live in flash);
// AVR-PROGMEM-safe. On the host ro_byte==plain so it matches exprbuf_str.
static void exprbuf_rostr(csp_exprbuf_t* bp, rostring_t s)
{
    uint8_t c;
    const uint8_t* sp = (const uint8_t*) s;
    while ((c = ro_byte(sp)) != 0) {
	exprbuf_char(bp, c);
	sp++;
    }
}

// append the length-prefixed string at a logical position (ROM flash or RAM);
// AVR-PROGMEM-safe (reads byte by byte via csp_str_byte)
static void exprbuf_str_at(csp_rt_t* st, csp_exprbuf_t* bp, sindex_t pos)
{
    int len = csp_str_len(st, pos);
    int i;
    for (i = 0; i < len; i++) exprbuf_char(bp, csp_str_char(st, pos, i));
}

static void exprbuf_uint16(csp_exprbuf_t* bp, uint16_t v);

// A #local lists as `$N`, never by name.
//
// The name is a COMPILE-TIME convenience: nothing outside the module may read a
// local (ERR_LOCAL_SCOPE), and inside it the formula is what matters, not what
// the step was called. Printing the name suggested a value that lives somewhere
// and could be reached; `$3` says what it is -- the third step of this module's
// calculation.
//
// N counts locals from the start of the enclosing scope (the module, or the
// program for a global local), so a declaration and its uses carry the same
// number and a listing can be read.

// True when this leaf is a #local, i.e. lists as $N.
//
// NOT WRITTEN HERE any more: the body is in utils/words.terms, and
// gen/csp_words.h is one of the two things generated from it -- the other is
// the same word as micro-csp bytecode. Whether a board links this C or runs
// the bytecode is a build decision; the word is written once either way.
// tests/words.c runs both over the same inputs and fails if they disagree.
#include "csp_words.h"

static uint8_t exprbuf_var(csp_rt_t* st, csp_exprbuf_t* bp, uint16_t ix)
{
    uint8_t *start = exprbuf_ptr(bp);
    int m = bp->seto;      // set by the OP_SETO in front of this access
    int sx = bp->has_setox;
    uint16_t elem = 0;     // constant element index, when ix is a continuation
    bp->seto = 0;
    bp->has_setox = 0;

    if (m != 0) {
	exprbuf_str_at(st, bp, decl_name_pos(st, csp_object_decl(st, m)));
	exprbuf_char(bp, '.');
    }
    // A CONSTANT subscript folded to the element's own declaration, and a
    // continuation has no name -- rendering it printed nothing at all, so
    // `x = A[1]` listed as `x = `. Walk back to the head (continuations are
    // contiguous by construction) and put the index back.
    while (decl(st, INDEX(ix), cont) && (INDEX(ix) > 0)) {
	ix = INDEX(ix) - 1;
	elem++;
    }
    // A BUFFER SLICE -- `Buf[0]`, `Buf[2..3]` -- is a synthesised DECL_VIEW with
    // no name of its own (make_buf_view is the only place one is made, and it
    // always passes an empty name). Rendering that name printed NOTHING, so
    // `A[0] = 65` listed as `=65` and `T = B[0]` as `T=`.
    //
    // The rules RAN correctly the whole time; it was only the listing that lost
    // the subscript. Which is worse than it sounds twice over: a listing is how
    // a program comes off a board, and a line that lists as `=65` does not go
    // back in. It also reads as a broken feature -- looking at that output is
    // what made buffer byte-assignment and `B = A` both look like they did
    // nothing, when the first works and the second is simply one cycle behind.
    if (decl(st, INDEX(ix), type) == DECL_VIEW) {
	index_t pi   = decl(st, INDEX(ix), ca_id);
	uint16_t bit = decl(st, INDEX(ix), ca_bit);
	uint16_t len = (uint16_t)GET_FIELD_LEN(decl(st, INDEX(ix), ca_len));

	exprbuf_str_at(st, bp, decl_name_pos(st, MAKE_INDEX(0, pi)));
	// Byte form when it IS whole bytes, which is what `Buf[a]` and
	// `Buf[a..b]` produce -- the two that have to go back in as they came
	// out. A slice at a bit boundary comes from a pack, whose own printer
	// renders the `<<=` line instead, so it never reaches here.
	//
	// Not for a runtime subscript, `Buf[Pos]`: the view is the byte at 0
	// and the SETOX moves it, so the subscript below is the whole story --
	// printing both listed it as `Buf[0][Pos]`.
	if (!sx && ((bit & 7) == 0) && ((len & 7) == 0)) {
	    uint16_t lo = (uint16_t)(bit >> 3);
	    uint16_t hi = (uint16_t)(lo + (len >> 3) - 1);
	    exprbuf_char(bp, '[');
	    exprbuf_uint16(bp, lo);
	    if (hi != lo) {
		exprbuf_char(bp, '.'); exprbuf_char(bp, '.');
		exprbuf_uint16(bp, hi);
	    }
	    exprbuf_char(bp, ']');
	}
    }
    // A formula #local has no name and lists as $N. A #local ... in keeps
    // its name -- the instance binds it by that name -- and lists with it.
    else if (csp_is_local(st, ix) && (decl_name_pos(st, ix) == 0)) {
	exprbuf_char(bp, '$');
	exprbuf_uint16(bp, (uint16_t)csp_local_number(st, ix));
    }
    else
	exprbuf_str_at(st, bp, decl_name_pos(st, ix));
    if (sx) {                          // A[<expr>] -- runtime subscript
	exprbuf_char(bp, '[');
	exprbuf_strref(bp, bp->setox);
	exprbuf_char(bp, ']');
    }
    // A[<const>], and A[0] too when A is an array: `Yellow` alone reads as
    // the whole of it, which it is not.
    else if (elem || ((INDEX(ix) + 1 < st->ps.nd) &&
		      decl(st, INDEX(ix) + 1, cont))) {
	exprbuf_char(bp, '[');
	exprbuf_uint16(bp, elem);
	exprbuf_char(bp, ']');
    }
    return exprbuf_intern(bp, start, exprbuf_len(bp, start));
}

static void exprbuf_wrap(csp_exprbuf_t* bp, unsigned r, int outer)
{
    if (bp->prio[r] < outer) {
        exprbuf_char(bp, '(');
        exprbuf_strref(bp, bp->reg[r]);
	exprbuf_char(bp, ')');
    }
    else {
        exprbuf_strref(bp, bp->reg[r]);
    }
}

static void exprbuf_uint16(csp_exprbuf_t* bp, uint16_t v)
{
    // build digits least-significant first, then emit reversed. The old
    // if (v>=N) chain dropped interior zeros (100 -> "10", 205 -> "25").
    char tmp[6];   // 65535 == 5 digits
    int n = 0;
    if (v == 0) { exprbuf_char(bp, '0'); return; }
    while (v > 0) { tmp[n++] = (v % 10) + '0'; v /= 10; }
    while (n > 0) exprbuf_char(bp, tmp[--n]);
}

static void exprbuf_uint32(csp_exprbuf_t* bp, uint32_t v)
{
    char tmp[10];
    int n = 0;
    if (v == 0) { exprbuf_char(bp, '0'); return; }
    while (v > 0) { tmp[n++] = (char)((v % 10) + '0'); v /= 10; }
    while (n > 0) exprbuf_char(bp, tmp[--n]);
}

// A float constant, from its IEEE bits, as the node holds it: six decimals,
// the way a declaration's float lists.
static void exprbuf_float(csp_exprbuf_t* bp, uint32_t bits)
{
    fvalue_t v = fv_from_ieee(bits & 0x7FFFFFFFUL);
    uint32_t ip, fp, d;

    if (bits >> 31)
	exprbuf_char(bp, '-');
#if FVALUE_IS_FIXPOINT
    ip = (uint32_t)v >> 16;
    fp = (uint32_t)(((uint64_t)((uint32_t)v & 0xFFFF) * 1000000) >> 16);
#else
    ip = (uint32_t)v;
    fp = (uint32_t)((v - (fvalue_t)ip) * (fvalue_t)1000000 + (fvalue_t)0.5);
    if (fp >= 1000000) {
	fp -= 1000000;
	ip++;
    }
#endif
    exprbuf_uint32(bp, ip);
    exprbuf_char(bp, '.');
    for (d = 100000; d > 0; d /= 10)
	exprbuf_char(bp, (char)('0' + (fp / d) % 10));
}

static void exprbuf_int16(csp_exprbuf_t* bp, int16_t v)
{
    if (v < 0) {
	exprbuf_char(bp, '-');
	exprbuf_uint16(bp, -v);
    }
    else {
	exprbuf_uint16(bp, v);
    }
}

// convert string(ref) to integer
static int exprbuf_reftoi(csp_exprbuf_t* bp, uint8_t ref)
{
    uint8_t* ptr = bp->strptrs[REF_IDX(ref)];
    int len = bp->strlens[REF_IDX(ref)];
    int val = 0;
    while(len--)
	val = val*10 + (*ptr++ - '0');
    return val;
}

// true if ref string is a plain decimal number (an immediate)
static int exprbuf_ref_isnum(csp_exprbuf_t* bp, uint8_t ref)
{
    uint8_t* ptr = bp->strptrs[REF_IDX(ref)];
    int len = bp->strlens[REF_IDX(ref)];
    if (len == 0) return 0;
    while(len--) {
	if (*ptr < '0' || *ptr > '9') return 0;
	ptr++;
    }
    return 1;
}

static char hex(uint8_t v)
{
    if (v < 10) return v+'0';
    return (v-10) + 'a';
}

static void __xuint16(csp_exprbuf_t* bp, uint16_t v)
{
    exprbuf_char(bp, hex((v >> 12)&0xf));
    exprbuf_char(bp, hex((v >> 8)&0xf));
    exprbuf_char(bp, hex((v >> 4)&0xf));
    exprbuf_char(bp, hex((v >> 0)&0xf));
}

static void exprbuf_xuint16(csp_exprbuf_t* bp, uint16_t v)
{
    exprbuf_char(bp, '0');
    exprbuf_char(bp, 'x');
    __xuint16(bp, v);
}



static void exprbuf_alu(csp_exprbuf_t* bp,
			csp_instr_t* ip,
			rostring_t op,
			int arity, int prio)
{
    uint8_t* start = exprbuf_ptr(bp);
    if (arity == 1) {
	exprbuf_rostr(bp, op);
	exprbuf_wrap(bp, csp_instr_get_a_y(ip), prio);
    }
    else { // assume 2
	// Skip empty operands (from CHG in <- rules)
	int y_empty = (bp->strlens[bp->reg[csp_instr_get_a_y(ip)]] == 0);
	int z_empty = (bp->strlens[bp->reg[csp_instr_get_a_z(ip)]] == 0);
	if (y_empty && z_empty) {
	    bp->reg[csp_instr_get_a_x(ip)] = bp->reg[csp_instr_get_a_y(ip)];  // both empty
	    bp->prio[csp_instr_get_a_x(ip)] = prio;
	    return;
	}
	if (y_empty) {
	    bp->reg[csp_instr_get_a_x(ip)] = bp->reg[csp_instr_get_a_z(ip)];
	    bp->prio[csp_instr_get_a_x(ip)] = bp->prio[csp_instr_get_a_z(ip)];
	    return;
	}
	if (z_empty) {
	    bp->reg[csp_instr_get_a_x(ip)] = bp->reg[csp_instr_get_a_y(ip)];
	    bp->prio[csp_instr_get_a_x(ip)] = bp->prio[csp_instr_get_a_y(ip)];
	    return;
	}
	exprbuf_wrap(bp, csp_instr_get_a_y(ip), prio);
	exprbuf_rostr(bp, op);
	exprbuf_wrap(bp, csp_instr_get_a_z(ip), prio);
    }
    bp->reg[csp_instr_get_a_x(ip)] = exprbuf_intern(bp, start, exprbuf_len(bp, start));
    bp->prio[csp_instr_get_a_x(ip)] = prio;
}

static void exprbuf_fcall(csp_rt_t* st,
			  csp_exprbuf_t* bp,
			  csp_instr_t* ip)
{
    int i;
    uint8_t* start;
    const char* fname;
    int fnamelen;
    uint8_t fn;
    uint16_t argtypes;
    int usr = csp_instr_get_f_usr(ip);
    const csp_func_t* tab = usr ? st->ufuncs : csp_builtin_funcs;
    int rom = usr ? st->ufuncs_rom : BUILTIN_ROM;   // func table in ROM?
    int idx = csp_instr_get_f_idx(ip);
    int roname;

    // rom-aware field reads (host: ro_*==plain, so rom is a no-op there)
    fname    = rom ? (const char*)ro_ptr(&tab[idx].name) : tab[idx].name;
    fnamelen = rom ? ro_byte(&tab[idx].namelen)          : tab[idx].namelen;
    argtypes = rom ? ro_word(&tab[idx].argtypes)         : tab[idx].argtypes;
    roname   = (rom ? ro_byte(&tab[idx].flags) : tab[idx].flags) & FUNC_RONAME;

    // Copy the name into the buffer and intern THAT, so the interned reference
    // is deref-safe on AVR even when the name string lives in flash.
    {
	uint8_t* ns = exprbuf_ptr(bp);
	for (i = 0; i < fnamelen; i++)
	    exprbuf_char(bp, roname ? ro_byte((const uint8_t*)fname + i)
				    : (uint8_t)fname[i]);
	fn = exprbuf_intern(bp, ns, exprbuf_len(bp, ns));
    }
    start = exprbuf_ptr(bp);   // the fcall expression starts after the name copy

    exprbuf_strref(bp, fn);
    exprbuf_char(bp, '(');
    for (i = 0; i < MAX_ARGS; i++) {
	int a = (csp_instr_get_f_avt(ip) >> i*4) & 0xf;    // actual argument type
	int d = (argtypes >> i*4) & 0xf;     // declared argument type
	if (a == 0) break;
	if (i > 0) exprbuf_char(bp, ',');
	// a string literal arg is an immediate index into the string buffer
	if ((a == V_STRING) && exprbuf_ref_isnum(bp, bp->arg[i])) {
	    uint16_t sx = exprbuf_reftoi(bp, bp->arg[i]);
	    exprbuf_char(bp, '"');
	    exprbuf_str_at(st, bp, sx);
	    exprbuf_char(bp, '"');
	    continue;
	}
	switch(d) {
	case V_INDEX:
	case V_TIMER:
	case V_ANALOG:
	case V_EDGE:
	case V_DIGITAL: {
	    // convert argument assumed index integer. exprbuf_var writes the
	    // name inline into the fcall buffer (and interns it); we want the
	    // inline copy only -- an extra strref would render the name twice
	    // (the "T1T1"/"XX" bug), since here `start` precedes the loop.
	    // Take the RAW value (argi), never the rendered text: a CURRENT-
	    // relative index exceeds int16 range, so it renders as "-2035" or
	    // "0xF80D", and parsing either back as decimal gives a bogus decl
	    // index -> SIGSEGV in the name lookup.
	    (void)exprbuf_var(st, bp, bp->argi[i]);
	    break;
	}
	default:
	    exprbuf_strref(bp, bp->arg[i]);
	    break;
	}
    }
    exprbuf_char(bp, ')');
    bp->reg[csp_instr_get_f_x(ip)] = exprbuf_intern(bp, start, exprbuf_len(bp, start));
    // printf("FCALL: R%d = '%s'\n", ip->f.x, bp->reg[ip->f.x]);
    bp->prio[csp_instr_get_f_x(ip)] = 110;
}
// Name of a config part (<var>.<part>). Used by the disassembler and by
// /settings, which prints stored entries in the same `name.part` form.
rostring_t csp_part_name(csp_part_t part)
{
    switch (part) {
    case PART_PIN:      return ros_pin;
    case PART_PORT:     return ros_port;
    case PART_DIR:      return ros_dir;
    case PART_PWM:      return ros_pwm;
    case PART_ENDIAN:   return ros_endian;
    case PART_PULLUP:   return ros_pullup;
    case PART_PULLDOWN: return ros_pulldown;
    case PART_PERIOD:   return ros_period;
    case PART_FIRED:    return ros_fired;
    case PART_ID:       return ros_id;
    case PART_RX:       return ros_rx;
    case PART_TX:       return ros_tx;
    case PART_DLC:      return ros_dlc;
    case PART_LEN:      return ros_len;
    case PART_VAL:
    default:            return ros_value;
    }
}

// The per-module (and global) state variable is always the internally-created
// DECL_VARIABLE named "State". State numbers render symbolically only for it,
// so a plain "T==1" or "T=1" is never mistaken for a state.
// The runtime's state_is_state_var, which this used to be a second copy of.
#define is_state_var(st, mem) state_is_state_var((st), (index_t)(mem))

// True if `snum` is one of the states of the #in block currently being listed --
// used to drop its State==<s> term from a rule's condition (the #in header shows
// the states). See the multi-state block reconstruction in cmd_list.
#if 0
static int in_list_states(csp_rt_t* st, int snum)
{
    int k;
    for (k = 0; k < st->list_nstate; k++)
	if (st->list_states[k] == snum)
	    return 1;
    return 0;
}
#endif

// If mem is the state variable and imm names a declared state, append that
// state's name and return 1; otherwise leave the buffer untouched, return 0.
// Shared by the EQI (State==) and STI (State=) disassembly.
static int exprbuf_state_name(csp_rt_t* st, csp_exprbuf_t* bp,
			      uint16_t mem, int imm)
{
    if (!is_state_var(st, mem))
	return 0;
    {
	sindex_t np = state_name_pos(st, imm);
	if (np > 0) {
	    exprbuf_str_at(st, bp, np);
	    return 1;
	}
    }
    return 0;
}

// How a store renders. BIND while csp_print_binding renders a `#local ... in'
// binding: the bare member name and `<-', as the object's line writes it --
// `#M m X <- expr'. RHS while csp_print_formula renders a `#local ... out':
// the formula alone, for the declaration's own line.
#define STORE_PLAIN 0
#define STORE_BIND  1
#define STORE_RHS   2
static int store_mode;

static void exprbuf_store(csp_rt_t* st,
			  csp_exprbuf_t* bp,
			  csp_instr_t* ip, int rimp)
{
    uint8_t* start;
    uint8_t  var;

    if (store_mode == STORE_BIND)
	bp->seto = 0;                   // X, not m.X
    var = exprbuf_var(st, bp, csp_instr_get_m_mem(ip));
    start = exprbuf_ptr(bp);
    if (store_mode != STORE_RHS) {
	exprbuf_strref(bp, var);
	if (rimp || (store_mode == STORE_BIND)) {
	    exprbuf_char(bp, '<'); exprbuf_char(bp, '-');
	}
	else exprbuf_char(bp, '=');
    }
    // A string literal compiles to an OP_LI carrying a POSITION in the string
    // table, and the instruction stream keeps no type -- so on its own the
    // disassembler renders `A = 54`. The destination decl knows better: when it
    // is V_STRING and the source is a literal (prio 110, what OP_LI/OP_LIU leave
    // behind), print the string it points at instead of the index. Without this
    // a listing with a string in it cannot be pasted back.
    if ((decl(st, INDEX(csp_instr_get_m_mem(ip)), vt) == V_STRING) &&
	(bp->prio[csp_instr_get_m_x(ip)] == 110)) {
	exprbuf_char(bp, '"');
	if (bp->regi[csp_instr_get_m_x(ip)] > 0)
	    exprbuf_str_at(st, bp, (sindex_t)bp->regi[csp_instr_get_m_x(ip)]);
	exprbuf_char(bp, '"');
    }
    else
	exprbuf_strref(bp, bp->reg[csp_instr_get_m_x(ip)]);

    bp->reg[csp_instr_get_m_x(ip)] = exprbuf_intern(bp, start, exprbuf_len(bp, start));
    bp->prio[csp_instr_get_m_x(ip)] = 5;
    if (bp->nbody < MAX_BODY)
	bp->body[bp->nbody++] = bp->reg[csp_instr_get_m_x(ip)];
}

// STP: config-part assignment (<var>.<part> = rhs). The part is in ip->m.y.
static void exprbuf_store_part(csp_rt_t* st,
			       csp_exprbuf_t* bp,
			       csp_instr_t* ip)
{
    uint8_t* start;
    uint8_t  var;

    var = exprbuf_var(st, bp, csp_instr_get_m_mem(ip));
    start = exprbuf_ptr(bp);
    exprbuf_strref(bp, var);
    exprbuf_char(bp, '.');
    exprbuf_rostr(bp, csp_part_name((csp_part_t)csp_instr_get_m_y(ip)));
    exprbuf_char(bp, '=');
    // A direction is written `out` in the source, so list it that way instead of
    // the 2 it compiles to -- otherwise the line reads like a magic number and
    // says nothing about which way the pin turned. Only for a LITERAL right-hand
    // side (prio 110 is what OP_LI/OP_LIU leave behind); an expression that
    // computes a direction has no name to print and stays as written.
    if (((csp_part_t)csp_instr_get_m_y(ip) == PART_DIR) && (bp->prio[csp_instr_get_m_x(ip)] == 110))
	exprbuf_rostr(bp, csp_fmt_pindir((uint8_t)bp->regi[csp_instr_get_m_x(ip)]));
    else
	exprbuf_strref(bp, bp->reg[csp_instr_get_m_x(ip)]);

    bp->reg[csp_instr_get_m_x(ip)] = exprbuf_intern(bp, start, exprbuf_len(bp, start));
    bp->prio[csp_instr_get_m_x(ip)] = 5;
    if (bp->nbody < MAX_BODY)
	bp->body[bp->nbody++] = bp->reg[csp_instr_get_m_x(ip)];
}

// STI: store immediate to memory (<var> = imm). The immediate is in ip->mi.imm;
// ip->mi.x is the (runtime-dead) register the rule's NEXT points at, so the
// interned string is recorded there to render the rule body cleanly.
static void exprbuf_store_imm(csp_rt_t* st,
			      csp_exprbuf_t* bp,
			      csp_instr_t* ip)
{
    uint8_t* start;
    uint8_t  var;

    // The same three renderings as exprbuf_store: a binding of a small
    // constant (`#M m X <- 3') compiles to STI, not LI+ST.
    if (store_mode == STORE_BIND)
	bp->seto = 0;
    var = exprbuf_var(st, bp, csp_instr_get_mi_mem(ip));
    start = exprbuf_ptr(bp);
    if (store_mode != STORE_RHS) {
	exprbuf_strref(bp, var);
	if (store_mode == STORE_BIND) {
	    exprbuf_char(bp, '<'); exprbuf_char(bp, '-');
	}
	else
	    exprbuf_char(bp, '=');
    }
    // A V_STRING destination means the immediate is a string HANDLE, not a
    // number: render what it names, or a listing cannot be pasted back.
    //
    // exprbuf_store has always done this; this path never had to, because a
    // string used to be addressed by its BYTE OFFSET and those outgrew the
    // immediate field almost immediately -- so `A = "hi"` compiled to LI+ST and
    // came out through the other function. A handle is small, STI fits it, and
    // the gap that was always here started showing.
    if (!exprbuf_state_name(st, bp, csp_instr_get_mi_mem(ip), csp_instr_get_mi_imm(ip))) {
	if (decl(st, INDEX(csp_instr_get_mi_mem(ip)), vt) == V_STRING) {
	    exprbuf_char(bp, '"');
	    if (csp_instr_get_mi_imm(ip) > 0)
		exprbuf_str_at(st, bp, (sindex_t)csp_instr_get_mi_imm(ip));
	    exprbuf_char(bp, '"');
	}
	else
	    exprbuf_int16(bp, csp_instr_get_mi_imm(ip));
    }

    bp->reg[csp_instr_get_mi_x(ip)] = exprbuf_intern(bp, start, exprbuf_len(bp, start));
    bp->prio[csp_instr_get_mi_x(ip)] = 5;
    if (bp->nbody < MAX_BODY)
	bp->body[bp->nbody++] = bp->reg[csp_instr_get_mi_x(ip)];
}

static void exprbuf_ld(csp_rt_t* st,
		       csp_exprbuf_t* bp,
		       csp_instr_t* ip)
{
    uint8_t  var = exprbuf_var(st, bp, csp_instr_get_m_mem(ip));
    bp->reg[csp_instr_get_m_x(ip)] = var;
    bp->prio[csp_instr_get_m_x(ip)] = 110;
}

// LDP: config-part read (<var>.<part>). The part is in ip->m.y.
static void exprbuf_ld_part(csp_rt_t* st,
			    csp_exprbuf_t* bp,
			    csp_instr_t* ip)
{
    uint8_t* start;
    uint8_t  var = exprbuf_var(st, bp, csp_instr_get_m_mem(ip));

    start = exprbuf_ptr(bp);
    exprbuf_strref(bp, var);
    exprbuf_char(bp, '.');
    exprbuf_rostr(bp, csp_part_name((csp_part_t)csp_instr_get_m_y(ip)));
    bp->reg[csp_instr_get_m_x(ip)] = exprbuf_intern(bp, start, exprbuf_len(bp, start));
    bp->prio[csp_instr_get_m_x(ip)] = 110;
}

// exprbuf contains rule condition
static void exprbuf_rule(csp_rt_t* st, csp_exprbuf_t* bp, csp_instr_t* ip)
{
    if (csp_will_output())
	exprbuf_print(bp, bp->reg[csp_instr_get_r_cnd(ip)]);
}

// exprbuf contains rule body - print side-effects then final expression
static void exprbuf_body(csp_rt_t* st, csp_exprbuf_t* bp, csp_instr_t* ip)
{
    int i;
    for (i = 0; i < bp->nbody; i++) {
	if (i > 0) csp_print_char(',');
	exprbuf_print(bp, bp->body[i]);
    }
    // add final expression if different from last body element
    if (bp->nbody == 0 || bp->body[bp->nbody-1] != bp->reg[csp_instr_get_x_x(ip)]) {
	if (bp->nbody > 0) csp_print_char(',');
	exprbuf_print(bp, bp->reg[csp_instr_get_x_x(ip)]);
    }
}

// Is register reg (produced at instr i) read by a later instruction
// before being redefined or the rule ends? Used to tell a void
// statement-call (print) from a call whose result is consumed (x=f()).
static int reg_consumed(csp_rt_t* st, int i, int reg)
{
    int j;
    tok_t t;

    for (j = i+1; j < st->ps.nn; j++) {
	csp_instr_t ipv;
	csp_instr_t* ip = &ipv;
	csp_load_instr(st, j, &ipv);
	switch (csp_instr_get_op(ip)) {
	case OP_SEGMENT:
	    j += csp_instr_get_sg_num(ip);   // identifier text, not code
	    continue;
	case OP_NEXT:
	case OP_RULE:
	    return 0;  // rule boundary, never read
	case OP_ST:
	case OP_STP:
	case OP_STIMP:
	case OP_CHG:
	    if (csp_instr_get_m_x(ip) == reg) return 1;
	    break;
	case OP_ARG:
	    if (csp_instr_get_i_x(ip) == reg) return 1;
	    break;
	case OP_LD:
	case OP_LDP:
	    if (csp_instr_get_m_x(ip) == reg) return 0;  // redefined
	    break;
//	case OP_EQI:
//	    if (csp_instr_get_mi_x(ip) == reg) return 0; // redefined
//	    break;
	case OP_LI:
	case OP_LIU:
	case OP_LIH:
	case OP_LIFH:
	    if (csp_instr_get_i_x(ip) == reg) return 0;  // redefined
	    break;
	case OP_CALL:
	    if (csp_instr_get_f_x(ip) == reg) return 0;  // redefined
	    break;
	case OP_MOV:
	case OP_CVTIF:
	case OP_CVTFI:
	    if (csp_instr_get_a_y(ip) == reg) return 1;
	    if (csp_instr_get_a_x(ip) == reg) return 0;  // redefined
	    break;
	default:
	    t = (tok_t) ro_byte(&op_tok[csp_instr_get_op(ip)]);
	    if (op_table_arity(t) >= 0) {
		if (csp_instr_get_a_y(ip) == reg || csp_instr_get_a_z(ip) == reg) return 1;
		if (csp_instr_get_a_x(ip) == reg) return 0;  // redefined
	    }
	    break;
	}
    }
    return 0;
}

//
// trace instructions util
// 1. OP_RULE  then we have a condition expression
// 2. OP_NEXT  then we have a body expression
//
// The comparison that reads the same with its operands the other way round.
// Only the ORDERED ones have a mirror -- `==` and `!=` are their own, which is
// why the compiler never sets swap on them.
static tok_t mirror_tok(tok_t t)
{
    switch (t) {
    case LT:    return GT;
    case LTEQ:  return GTEQ;
    case GT:    return LT;
    case GTEQ:  return LTEQ;
    default:    return t;
    }
}



static int exprbuf_expr(csp_rt_t* st, csp_exprbuf_t* bp, int i)
{
    while(i < st->ps.nn) {
	tok_t t;
	csp_instr_t ipv;
	csp_instr_t* ip = &ipv;
	csp_load_instr(st, i, &ipv);
	switch(csp_instr_get_op(ip)) {
	    // Identifier text sitting in the stream. Step the whole run: reading
	    // the payload as instructions renders characters as operands, and the
	    // register it interns them into is the one the caller reads back to
	    // decide whether a rule's condition is the implicit `-1`.
	case OP_SEGMENT:
	    i += csp_instr_get_sg_num(ip);
	    break;
	case OP_SETO:
	    // Names the object for the NEXT variable rendered. Mirrors the
	    // runtime's one-shot exactly, so the listing cannot disagree with
	    // what the instruction stream actually does.
	    bp->seto = (uint8_t)csp_instr_get_o_obj(ip);
	    break;
	case OP_SETOX:
	    // The subscript for the NEXT variable rendered -- the one-shot the
	    // runtime uses, mirrored. The index expression was computed by the
	    // instructions above, so its rendered text is already interned in
	    // this register; exprbuf_var puts it between the brackets.
	    bp->has_setox = 1;
	    bp->setox = bp->reg[csp_instr_get_ox_x(ip)];
	    break;
	    // A BLOCK GATE ENDS THE EXPRESSION. What follows belongs to the block,
	    // and its first instruction reuses the register the gate's condition
	    // landed in -- so running on would render that condition as whatever
	    // the block's first rule loaded. An #in gate never appears inside a
	    // rule body (the listing consumes it before the rule starts), so
	    // stopping here costs that case nothing.
	case OP_NINSTATE:
	case OP_INSTATE:
	    return i;
	case OP_RULE:
	    exprbuf_rule(st, bp, ip);
	    return i+1;
	case OP_NEXT:
	    exprbuf_body(st, bp, ip);
	    return i+1;
        case OP_ST:  // assignment in body
	    exprbuf_store(st, bp, ip, 0);
	    break;
	case OP_STP:  // config-part assignment (<var>.<part> = rhs)
	    exprbuf_store_part(st, bp, ip);
	    break;
	case OP_STI:  // store immediate (<var> = imm, mirror of EQI)
	    exprbuf_store_imm(st, bp, ip);
	    break;
	case OP_STIMP:  // reactive assignment (<-)
	    exprbuf_store(st, bp, ip, 1);
	    break;
	case OP_TMO: {
	    // `timeout(T)`. It stopped being a call, so the listing has to build
	    // the text the source had -- exprbuf_fcall reads a function table
	    // index, and there is no index here, only the timer.
	    // The timer FIRST: exprbuf_var writes its characters into the buffer
	    // and hands back a span for them. Called inside the text below it
	    // would put the name in twice -- once as characters, once through the
	    // reference -- and `timeout(T)` listed as `timeout(TT)`.
	    uint8_t v = exprbuf_var(st, bp, csp_instr_get_m_mem(ip));
	    uint8_t* start = exprbuf_ptr(bp);
	    exprbuf_rostr(bp, ros_timeout);
	    exprbuf_char(bp, '(');
	    exprbuf_strref(bp, v);
	    exprbuf_char(bp, ')');
	    bp->reg[csp_instr_get_m_x(ip)] = exprbuf_intern(bp, start, exprbuf_len(bp, start));
	    bp->prio[csp_instr_get_m_x(ip)] = 110;
	    break;
	}
	case OP_CHG:
	    // Mark register as "reactive condition" - empty string for AND to skip
	    bp->reg[csp_instr_get_m_x(ip)] = exprbuf_intern(bp, (uint8_t*)"", 0);
	    bp->prio[csp_instr_get_m_x(ip)] = 110;
	    break;
	case OP_ARG:
	    bp->arg[csp_instr_get_i_imm(ip)] = bp->reg[csp_instr_get_i_x(ip)];
	    bp->argi[csp_instr_get_i_imm(ip)] = bp->regi[csp_instr_get_i_x(ip)];
	    break;
	case OP_CALL:
	    exprbuf_fcall(st, bp, ip);
	    // A call result that is not consumed later is a void
	    // statement (e.g. print) and belongs in the body list.
	    if (!reg_consumed(st, i, csp_instr_get_f_x(ip))) {
		if (bp->nbody < MAX_BODY)
		    bp->body[bp->nbody++] = bp->reg[csp_instr_get_f_x(ip)];
	    }
	    break;
        case OP_LD:
	    exprbuf_ld(st, bp, ip);
	    break;
	case OP_LDP:  // config-part read (<var>.<part>)
	    exprbuf_ld_part(st, bp, ip);
	    break;
        case OP_LIU: {
            uint8_t *start = exprbuf_ptr(bp);
            exprbuf_xuint16(bp, (uint16_t)csp_instr_get_i_imm(ip));
	    bp->reg[csp_instr_get_i_x(ip)] = exprbuf_intern(bp,start,exprbuf_len(bp, start));
	    bp->regi[csp_instr_get_i_x(ip)] = (uint16_t)csp_instr_get_i_imm(ip);   // keep the number, not the text
            bp->prio[csp_instr_get_i_x(ip)] = 110;
            break;
	}
	    /*
	case OP_EQI: {
	    uint8_t *start = exprbuf_ptr(bp);
	    // Inside a listed #in <S> block, the per-rule State==S gate is implied
	    // by the block header -- render it empty so AND drops it from the cond.
    // A bare NORMAL+ rule (list_implicit) is guarded by the injected
	    // State==INIT||State==NORMAL; drop both terms so it lists bare (the OR
	    // of two empty operands collapses to empty in exprbuf_alu). Inside a
	    // multi-state `#in A B C` block, drop every State==<listed> term the
	    // same way, so the block's OR-guard vanishes under the #in header.
	    if (is_state_var(st, csp_instr_get_mi_mem(ip)) &&
		(((st->list_state >= 0) && (csp_instr_get_mi_imm(ip) == st->list_state)) ||
		 in_list_states(st, csp_instr_get_mi_imm(ip)) ||
		 (st->list_implicit && ((csp_instr_get_mi_imm(ip) == STATE_INIT) ||
					(csp_instr_get_mi_imm(ip) == STATE_NORMAL))))) {
		bp->reg[csp_instr_get_a_x(ip)] = exprbuf_intern(bp, (uint8_t*)"", 0);
		bp->prio[csp_instr_get_a_x(ip)] = 110;
		break;
	    }
	    exprbuf_var(st, bp, csp_instr_get_mi_mem(ip));
	    exprbuf_char(bp, '='); exprbuf_char(bp, '=');
	    if (!exprbuf_state_name(st, bp, csp_instr_get_mi_mem(ip), csp_instr_get_mi_imm(ip)))
		exprbuf_int16(bp, csp_instr_get_mi_imm(ip));
	    bp->reg[csp_instr_get_a_x(ip)] = exprbuf_intern(bp,start,exprbuf_len(bp, start));
	    bp->prio[csp_instr_get_a_x(ip)] = 60;
	    break;
	}
	    */
        case OP_LIFH: {
	    // A float constant: its IEEE bits, the low half from the LIU before
	    // it unless lz says there is none.
            uint8_t *start = exprbuf_ptr(bp);
	    uint32_t b = ((uint32_t)(uint16_t)csp_instr_get_i_imm(ip) << 16) |
		(csp_instr_get_i_lz(ip) ? 0 : bp->regi[csp_instr_get_i_x(ip)]);
	    exprbuf_float(bp, b);
	    bp->reg[csp_instr_get_i_x(ip)] = exprbuf_intern(bp,start,exprbuf_len(bp, start));
            bp->prio[csp_instr_get_i_x(ip)] = 110;
            break;
	}
        case OP_LIH: {
	    // The high half of the constant the LIU before it started: the
	    // listing says the whole 32-bit value, as it would be written.
	    // `0x0149.0x9700' was printed here once -- csp reads that as 0x0149
	    // and the rest is lost, so a listing typed back in had Repeat = 329
	    // where the program said 21600000.
            uint8_t *start = exprbuf_ptr(bp);
	    uint32_t v = ((uint32_t)(uint16_t)csp_instr_get_i_imm(ip) << 16) |
		bp->regi[csp_instr_get_i_x(ip)];   // from LIU

	    if (v <= 0x7fffffff)
		exprbuf_uint32(bp, v);
	    else {
		exprbuf_char(bp, '0');
		exprbuf_char(bp, 'x');
		__xuint16(bp, (uint16_t)(v >> 16));
		__xuint16(bp, (uint16_t)v);
	    }
	    bp->reg[csp_instr_get_i_x(ip)] = exprbuf_intern(bp,start,exprbuf_len(bp, start));
            bp->prio[csp_instr_get_i_x(ip)] = 110;
            break;
	}
        case OP_LI: {
            uint8_t *start = exprbuf_ptr(bp);
            exprbuf_int16(bp, csp_instr_get_i_imm(ip));
	    bp->reg[csp_instr_get_i_x(ip)] = exprbuf_intern(bp,start,exprbuf_len(bp, start));
	    bp->regi[csp_instr_get_i_x(ip)] = (uint16_t)csp_instr_get_i_imm(ip);   // keep the number, not the text
            bp->prio[csp_instr_get_i_x(ip)] = 110;
            break;
	}
	case OP_MOV:
	case OP_CVTIF:   // type conversion is implicit in display
	case OP_CVTFI: {
	    bp->reg[csp_instr_get_a_x(ip)] = bp->reg[csp_instr_get_a_y(ip)];
	    bp->prio[csp_instr_get_a_x(ip)] = bp->prio[csp_instr_get_a_y(ip)];
	    break;
	}
	default:
	    t = (tok_t) ro_byte(&op_tok[csp_instr_get_op(ip)]);
	    // `a > b` was emitted as `b < a` (csp_instr_alu_t.swap), so putting
	    // the source back takes BOTH halves: exchange the operands AND mirror
	    // the operator. Either one alone renders a different program -- `a < b`
	    // or `b > a` -- and a listing is meant to paste back as source.
	    if (csp_instr_get_a_swap(ip)) {
		csp_instr_t sw;

		memcpy(&sw, ip, sizeof(sw));
		csp_instr_set_a_y(&sw, csp_instr_get_a_z(ip));
		csp_instr_set_a_z(&sw, csp_instr_get_a_y(ip));
		t = mirror_tok(t);
		if (op_table_arity(t) >= 0)
		    exprbuf_alu(bp, &sw, op_table_name(t),
				op_table_arity(t), op_table_prec(t));
		break;
	    }
	    if (op_table_arity(t) >= 0) {
		exprbuf_alu(bp, ip, op_table_name(t),
			    op_table_arity(t), op_table_prec(t));
	    }
	    break;
	}
	i++;
    }
    return i;
}

// ci:
//    Condition
// ri: OP_RULE: if !ri then NEXT
//
// ni: OP_NEXT:
//
// The condition of a `#when` gate, rendered from the instructions between the
// end of the previous rule and the gate. Exactly the machinery a rule's `?`
// condition uses: build the expression with output off, then print the string
// that landed in the register the gate tests.
int csp_print_when(csp_rt_t* st, int from, int gate)
{
    static csp_exprbuf_t buf;
    void* savef;
    unsigned r = (unsigned)instr(st, gate, in_x);

    exprbuf_init(&buf);
    savef = csp_set_file_output(NULL);
    exprbuf_expr(st, &buf, from);
    csp_set_file_output(savef);
    if (r < MAX_REGS)
	exprbuf_print(&buf, buf.reg[r]);
    return 0;
}


// The object whose `#local ... in` the rule at OP_RULE `ri' binds, or 0.
// Recognised by its target and nothing else: a store into a #local ... in
// member of an object can only have come from a binding, since every other
// assignment to a local is refused (coerce_assign).
int csp_rule_binding(csp_rt_t* st, int ri)
{
    int i, obj = 0, seto = 0;

    for (i = ri + 1; i < st->ps.nn; i++) {
	opcode_t op = csp_iop(st, i);
	if (op == OP_NEXT)
	    break;
	if (op == OP_SETO)
	    seto = (int)instr(st, i, o_obj);
	else if ((op == OP_ST) || (op == OP_STIMP) || (op == OP_STI) ||
		 (op == OP_STP)) {
	    // A small constant compiles to STI (fits_sti), which carries its
	    // target in the same field.
	    index_t m = (op == OP_STI) ? INDEX(instr(st, i, mi_mem))
				       : INDEX(instr(st, i, m_mem));
	    if (((op != OP_ST) && (op != OP_STI)) || (seto == 0) ||
		(decl(st, m, type) != DECL_VARIABLE) || !decl(st, m, local) ||
		!(decl(st, m, dir) & DIR_IN) || (decl(st, m, name) == 0))
		return 0;
	    obj = seto;
	    seto = 0;
	}
	else
	    seto = 0;                   // a SETO names only the next access
    }
    return obj;
}

// A binding as the object's line writes it: `X<-expr'. `i' is where the rule
// starts, as for csp_print_rule.
int csp_print_binding(csp_rt_t* st, int i)
{
    int r;
    store_mode = STORE_BIND;
    r = csp_print_rule(st, i);
    store_mode = STORE_PLAIN;
    return r;
}

// The `#local ... out' whose formula the rule at OP_RULE `ri' is, or -1. Its
// one store goes to the named out-local itself, with no object in front.
int csp_rule_defines_out(csp_rt_t* st, int ri)
{
    int i, seto = 0, found = -1;

    for (i = ri + 1; i < st->ps.nn; i++) {
	opcode_t op = csp_iop(st, i);
	if (op == OP_NEXT)
	    break;
	if (op == OP_SETO)
	    seto = 1;
	else if ((op == OP_ST) || (op == OP_STI)) {
	    index_t m = (op == OP_STI) ? INDEX(instr(st, i, mi_mem))
				       : INDEX(instr(st, i, m_mem));
	    if (seto || (decl(st, m, type) != DECL_VARIABLE) ||
		!decl(st, m, local) || (decl(st, m, dir) != DIR_OUT) ||
		(decl(st, m, name) == 0))
		return -1;
	    found = (int)m;
	    seto = 0;
	}
	else if ((op == OP_STIMP) || (op == OP_STP))
	    return -1;
	else
	    seto = 0;
    }
    return found;
}

// A binding that only stores a constant: 1 with the member and the value, 0
// otherwise. What a default looks like -- csp_parse_object writes one for an
// instance that leaves a #local ... in unbound -- so the listing can tell it
// from a binding somebody wrote.
int csp_rule_const_store(csp_rt_t* st, int ri, index_t* member, value_t* v)
{
    int i, stored = 0;
    value_t r;

    r.u = 0;
    for (i = ri + 1; i < st->ps.nn; i++) {
	opcode_t op = csp_iop(st, i);
	if (op == OP_NEXT)
	    break;
	switch (op) {
	case OP_SETO:
	    break;
	case OP_LI:
	    r.i = (ivalue_t)instr(st, i, i_imm);
	    break;
	case OP_LIU:
	    r.u = (uvalue_t)(uint16_t)instr(st, i, i_imm);
	    break;
	case OP_LIH:
	    r.u |= ((uvalue_t)(uint16_t)instr(st, i, i_imm)) << 16;
	    break;
	case OP_LIFH:   // the IEEE bits, as a declaration's start value has them
	    r.u = (instr(st, i, i_lz) ? 0 : (r.u & 0xFFFF)) |
		(((uvalue_t)(uint16_t)instr(st, i, i_imm)) << 16);
	    break;
	case OP_ST:
	    *member = INDEX(instr(st, i, m_mem));
	    *v = r;
	    stored++;
	    break;
	case OP_STI:
	    *member = INDEX(instr(st, i, mi_mem));
	    v->i = (ivalue_t)instr(st, i, mi_imm);
	    stored++;
	    break;
	default:
	    return 0;
	}
    }
    return stored == 1;
}

// That formula alone, for the declaration's line.
int csp_print_formula(csp_rt_t* st, int i)
{
    int r;
    store_mode = STORE_RHS;
    r = csp_print_rule(st, i);
    store_mode = STORE_PLAIN;
    return r;
}

int csp_print_rule(csp_rt_t* st, int i)
{
    int Lc = i;
    // STATIC, not a local. This is ~420 bytes on AVR (buf[MAX_STR_BUF] plus 64
    // string pointers and their lengths), and the stack it sat on grows DOWN
    // from RAMEND toward the arena -- whose top is where RAM declarations live,
    // because they grow down from there. On a mega the gap measured 626 bytes
    // while /list alone needed this 423 plus two nested token_t tv[24]. The
    // stack reached the arena and the newest declarations were overwritten;
    // what came back was a ro_decl() stack temporary (a verbatim ROM record).
    // As .bss it is accounted for by freeRam() at boot, so the arena simply
    // claims that much less -- the same RAM, but declared instead of a hidden
    // spike. csp_print_rule is called only from cmd_list and never recurses.
    static csp_exprbuf_t buf;

    while(i < st->ps.nn) {
	csp_instr_t ipv;   // ROM or RAM instr, by value
	csp_load_instr(st, i, &ipv);
	if (csp_instr_get_op(&ipv) == OP_SEGMENT) {               // identifier text, not code
	    i += csp_instr_get_sg_num(&ipv) + 1;
	    continue;
	}
	if (csp_instr_get_op(&ipv) == OP_RULE) {
	    csp_instr_t* ip = &ipv;
	    void* savef;
	    exprbuf_init(&buf);
	    exprbuf_expr(st, &buf, i+1);   // print body
	    // Build condition in buffer, check if non-empty. A bare NORMAL+ rule
	    // carries an implicit State==INIT||State==NORMAL guard the user never
	    // wrote -- suppress it (see OP_EQI below) so the rule lists back bare.
	    st->list_implicit = csp_instr_get_r_implicit(ip);
	    exprbuf_init(&buf);
	    savef = csp_set_file_output(NULL);
	    exprbuf_expr(st, &buf, Lc); // build but don't print
	    csp_set_file_output(savef);
	    st->list_implicit = 0;
	    // No guard, or the compiler's `-1' for none (see csp_compile.c's
	    // asm_LI(st, cnd, -1)). A truth value is 1, so no comparison folds to
	    // it: a guard the folder found always true lists as `? 1'.
	    switch(buf.strlens[buf.reg[csp_instr_get_r_cnd(ip)]]) {
	    case 0:
		break;
	    case 2:
		if ((buf.buf[buf.reg[csp_instr_get_r_cnd(ip)]] == '-') &&
		    (buf.buf[buf.reg[csp_instr_get_r_cnd(ip)]+1] == '1'))
		    break;
	    default:
		csp_print_lit(" ? ");
		exprbuf_print(&buf, buf.reg[csp_instr_get_r_cnd(ip)]);
	    }
	    // NO newline here: the caller closes the line, so /list can put its
	    // R/F tag there as a trailing comment instead of a leading column.
	    return i + instr(st, i, r_nxt) + 1;
	}
	i++;
    }
    return i;
}
