// CandySpeak compiler -- tokenizer, expression compiler, declaration parsers
// and the instruction emitter. Everything between source text and instructions.
//
// Split out of csp_rt.c so the boundary is a file rather than a convention. It
// is also the boundary CSP_EXEC_ONLY draws: a node that runs a ROM image (and
// EEPROM patches, which are stored already compiled) never parses text, so on
// such a build --gc-sections drops this whole translation unit. Measured on
// mega: 102 546 -> 38 542 bytes.
//
// The parse cursors it works through live in st->cs (csp_cstate_t) rather than
// loose in csp_rt_t, so it is visible when a runtime path reaches into parse
// state -- which is a bug: st->cs->sx moves to a module's own State between
// #module and #end, so anything running on a CYCLE must read st->gsx instead.
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "csp.h"
#include "csp_words.h"
#include "csp_strings.h"   // shared RODATA strings (generated from strings.tab)
#include "csp_parse.h"
#include "csp_print.h"
#include "csp_compile.h"
#include "csp_tok.h"
#include "csp_parse.h"

// An exec-only build has no compiler: a ROM image is produced on the host and
// an EEPROM patch is stored already compiled, so nothing on the target turns
// text into instructions. Guarded as a WHOLE rather than per-function -- the
// Arduino build compiles every .c in the sketch directory, and an empty
// translation unit is how you opt out there. It also means a call that should
// not exist becomes a LINK ERROR instead of a jump into unscanned pattern
// tables, which is exactly how ./csp-exec used to segfault on a source file.
#if !defined(CSP_EXEC_ONLY)

// Defined next to csp_parse_define, far below -- declared here because the
// expression parser resolves an unknown name through it.
NOINLINE static int def_lookup(csp_rt_t* st, const tstr_t* name,
			       vtype_t* vtp, value_t* valp);
NOINLINE int def_add_local_probe(csp_rt_t* st);
NOINLINE int def_add_local(csp_rt_t* st, const tstr_t* name, index_t di);
NOINLINE index_t def_lookup_local(csp_rt_t* st, const tstr_t* name);

#ifdef DEBUG
#include "csp_dump.h"
#include <stdio.h>
extern int debug;
#endif

#ifdef DEBUG
extern void print_rentry(csp_rt_t* st, char* name, rentry_t* rp);

void print_rentry(csp_rt_t* st, char* name, rentry_t* rp)
{
    DBG("%s={", name);
    if (rp->X) DBG("name=%.*s,", DNAME(st, rp->ix));
    DBG("flags=");
    if (rp->I) DBG("im ");
    if (rp->L) DBG("ld ");
    if (rp->X) DBG("ix ");
    DBG(",vt=%s", (char*)csp_fmt_vtype(rp->vt));
    if (rp->L) DBG(",reg=%d", rp->reg);
    if (rp->X) DBG(",ix=0x%04x", rp->ix);
    if (rp->I) { DBG(",val="); csp_print_value(st, rp->vt, rp->val); }
    DBG("}");
}
#endif

// The operator stack's marker encoding lives in csp_compile.h, which this file
// already includes. A second copy sat here and went stale the moment a second
// marker kind (array subscripts) moved the tag into the low byte -- nothing in
// this file uses them, and the duplicate only compiled because both definitions
// happened to agree.

#endif /* !CSP_EXEC_ONLY -- reopened after the accessors below */

// The compiler's own state. It lives HERE, on the compiler's side of the line,
// and csp_rt_t holds nothing but a pointer to it -- NULL on a node that only
// runs images, where none of these fields mean anything.
//
// A file static rather than something the caller allocates: there is one
// compiler, it is not re-entrant (the register allocator and the module cursor
// are single-threaded by construction), and a driver should not have to find
// storage for a type it never looks inside. Under CSP_EXEC_ONLY this whole file
// is compiled out, so the storage goes with it.
static csp_cstate_t the_cstate;

csp_cstate_t* csp_cstate(void)
{
    return &the_cstate;
}

// opcode => opcode type info
//
// OUTSIDE the exec-only guard, because it is a NAME TABLE and not compiler
// logic: csp_dump.c's disassembler reads it, and csp_dump.c is a host file that
// an exec-only HOST build still links (`make exec`, and `make rom` through
// ROM_TIER). Guarding it left those two with undefined csp_opcode_name /
// csp_opcode_arity.
//
// It costs a board nothing. csp_dump.c is not in the Arduino build at all, so
// nothing there references this, and --gc-sections drops an unreferenced RODATA
// array -- the guard was never what kept it off the target. (Same lesson as the
// weak rom_* symbols: a section the linker can see is unused is cheaper than an
// ifdef that has to be right.)
//
// No rows for `>`/`>=`: they are mirrored before anything indexes this table,
// and their enum values sit above it on purpose -- a designated initialiser
// for one would silently grow the array to 68 entries.
//
// The listing on a board does NOT come through here: csp_print.c renders a rule
// from op_tok[] and the token table, which is why it needs no opcode names.
const op_info_t op_info[] RODATA = {
    [OP_ADD] = {ros_ADD,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_SUB] = {ros_SUB,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_MUL] = {ros_MUL,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_DIV] = {ros_DIV,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_REM] = {ros_REM,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_SLA] = {ros_SLA,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_SRA] = {ros_SRA,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_BAND] = {ros_BAND,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_BOR] = {ros_BOR,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_BXOR] = {ros_BXOR,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_AND] = {ros_AND,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_OR] = {ros_OR,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_EQ] = {ros_ASSIGN,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_LT] = {ros_OLT,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_LTE] = {ros_OLTE,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_EQEQ] = {ros_OEQEQ,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_NEQ] = {ros_ONEQ,2,V_INTEGER,MAKE_TYPE2(V_INTEGER,V_INTEGER)},
    [OP_BNOT] = {ros_BNOT,1,V_INTEGER,MAKE_TYPE1(V_INTEGER)},
    [OP_NEG] = {ros_NEG,1,V_INTEGER,MAKE_TYPE1(V_INTEGER)},
    [OP_MOV] = {ros_OMOV,1,V_INTEGER,MAKE_TYPE1(V_INTEGER)},
    [OP_NOT] = {ros_NOT,1,V_INTEGER,MAKE_TYPE1(V_INTEGER)},
    [OP_CVTIF] = {ros_CVTIF,1,V_FLOAT,MAKE_TYPE1(V_INTEGER)},
    [OP_CVTFI] = {ros_CVTFI,1,V_INTEGER,MAKE_TYPE1(V_FLOAT)},
    [OP_FNEG] = {ros_FNEG,1,V_FLOAT,MAKE_TYPE1(V_FLOAT)},
    [OP_FMOV] = {ros_FMOV,1,V_FLOAT,MAKE_TYPE1(V_FLOAT)},
    [OP_FADD] = {ros_FADD,2,V_FLOAT,MAKE_TYPE2(V_FLOAT,V_FLOAT)},
    [OP_FSUB] = {ros_FSUB,2,V_FLOAT,MAKE_TYPE2(V_FLOAT,V_FLOAT)},
    [OP_FMUL] = {ros_FMUL,2,V_FLOAT,MAKE_TYPE2(V_FLOAT,V_FLOAT)},
    [OP_FDIV] = {ros_FDIV,2,V_FLOAT,MAKE_TYPE2(V_FLOAT,V_FLOAT)},
    [OP_FLT] = {ros_FLT,2,V_INTEGER,MAKE_TYPE2(V_FLOAT,V_FLOAT)},
    [OP_FLTE] = {ros_FLTE,2,V_INTEGER,MAKE_TYPE2(V_FLOAT,V_FLOAT)},
    [OP_FEQEQ] = {ros_FEQ,2,V_INTEGER,MAKE_TYPE2(V_FLOAT,V_FLOAT)},
    [OP_FNEQ] = {ros_FNEQ,2,V_INTEGER,MAKE_TYPE2(V_FLOAT,V_FLOAT)},
    [OP_ENTER] = {ros_ENTER,3,V_VOID,MAKE_TYPE0()},
    [OP_LEAVE] = {ros_LEAVE,3,V_VOID,MAKE_TYPE0()},
    [OP_NEW]   = {ros_NEW,3,V_VOID,MAKE_TYPE0()},
    [OP_LI]    = {ros_LI,3,V_VOID,MAKE_TYPE0()},
    [OP_LIU]   = {ros_LIU,3,V_VOID,MAKE_TYPE0()},
    [OP_LIH]   = {ros_LIH,3,V_VOID,MAKE_TYPE0()},
    [OP_LIFH]  = {ros_LIFH,3,V_VOID,MAKE_TYPE0()},
    [OP_ARG]   = {ros_ARG,3,V_VOID,MAKE_TYPE0()},
    [OP_ST]    = {ros_ST,3,V_VOID,MAKE_TYPE0()},
    [OP_STP]   = {ros_STP,3,V_VOID,MAKE_TYPE0()},
    [OP_STIMP] = {ros_STIMP,3,V_VOID,MAKE_TYPE0()},
    [OP_TMO]   = {ros_TMO,3,V_VOID,MAKE_TYPE0()},
    [OP_CHG]   = {ros_CHG,3,V_VOID,MAKE_TYPE0()},
    [OP_STI]   = {ros_STI,3,V_VOID,MAKE_TYPE0()},
    [OP_INSTATE] = {ros_INSTATE,3,V_VOID,MAKE_TYPE0()},
    [OP_NINSTATE] = {ros_NINSTATE,3,V_VOID,MAKE_TYPE0()},
    [OP_SETO] = {ros_SETO,3,V_VOID,MAKE_TYPE0()},
    [OP_SETOX] = {ros_SETOX,3,V_VOID,MAKE_TYPE0()},
    // Not an instruction anyone writes: a string segment header, named only so
    // the disassembler and the ROM generator can print it.
    [OP_SEGMENT] = {ros_SEGMENT,0,V_VOID,0},
    [OP_LD]    = {ros_LD,3,V_VOID,MAKE_TYPE0()},
    [OP_LDP]   = {ros_LDP,3,V_VOID,MAKE_TYPE0()},
    [OP_CALL]  = {ros_CALL,3,V_VOID,MAKE_TYPE0()},
    [OP_RULE]  = {ros_RULE,3,V_VOID,MAKE_TYPE0()},
    [OP_NEXT]  = {ros_NEXT,3,V_VOID,MAKE_TYPE0()},
    [OP_NOP]   = {ros_NOP,3,V_VOID,MAKE_TYPE0()},
};

uint8_t csp_opcode_rtype(opcode_t op)
{
    return ro_byte(&op_info[op].rtype);
}

uint8_t csp_opcode_arity(opcode_t op)
{
    return ro_byte(&op_info[op].arity);
}

const rochar* csp_opcode_name(opcode_t op)
{
    return (rochar*) ro_ptr(&op_info[op].name);
}

#if !defined(CSP_EXEC_ONLY)   /* the compiler proper resumes here */


NOINLINE static csp_instr_t* alloc_instr_ptr(csp_rt_t* st,int* pos,opcode_t op)
{
    int i;                        // logical instr index (or the dummy slot)
    csp_instr_t* ip;
    if (st->cs->ap == NULL) {
	i = MAX_INSTRS;           // scratch index (never fetched: ev folds inline)
	ip = &st->imm_scratch;    // write-only dummy for immediate `> expr` eval
    }
    else if ((st->ps.nn - st->rom_nn) >= MAX_INSTRS ||   // index cap, or
	     !mem_fits(st, sizeof(csp_instr_t))) {       // arena byte budget
	csp_set_error(st, ERR_TOO_MANY_INSTRUCTIONS);
	return NULL;
    }
    else {
	// The instruction area is about to grow. If it reaches the derived
	// tables they are void from here -- see csp_mid_note_instr.
	csp_mid_note_instr(st, sizeof(csp_instr_t));
	i = st->ps.nn++;
	ip = ram_instr_at(st, i);
	// Mirror number_rules: a rule body ends at NEXT/ENTER, so each one opens
	// the next body. The implicit body at the range base is the initial 1.
	if ((op == OP_NEXT) || (op == OP_ENTER))
	    st->n_rule_emit++;
    }
    csp_instr_set_op(ip, op);
    if (pos != NULL) *pos = i;
    return ip;
}

#if defined(CSP_HAVE_FIRED)
// See csp_rule_src in csp.h. Indexed by instruction; a file is kept as a
// small number into src_names, each name copied once -- the reader's buffer
// for it does not outlive the file.
const char* csp_src_file = NULL;
static struct { uint16_t line; uint8_t file; } *rule_src;
static int rule_src_cap;
static char* src_names[255];
static int src_nnames;

static int src_name(const char* f)
{
    int i;
    if (f == NULL)
	return 0;
    for (i = 0; i < src_nnames; i++)
	if (strcmp(src_names[i], f) == 0)
	    return i + 1;
    if ((src_nnames >= 255) || ((src_names[src_nnames] = strdup(f)) == NULL))
	return 0;
    return ++src_nnames;
}

static void rule_src_note(csp_rt_t* st, int i)
{
    if ((i < 0) || (i >= MAX_INSTRS))
	return;                     // an immediate `> expr`: no slot
    if (i >= rule_src_cap) {
	int ncap = i + 256;
	void* p = realloc(rule_src, (size_t)ncap * sizeof(*rule_src));
	if (p == NULL)
	    return;
	rule_src = p;
	memset(&rule_src[rule_src_cap], 0,
	       (size_t)(ncap - rule_src_cap) * sizeof(*rule_src));
	rule_src_cap = ncap;
    }
    rule_src[i].line = (uint16_t)st->ps.line;
    rule_src[i].file = (uint8_t)src_name(csp_src_file);
}

int csp_rule_src(index_t ip, const char** file)
{
    if (((int)ip >= rule_src_cap) || (rule_src[ip].line == 0)) {
	*file = "";
	return 0;
    }
    *file = rule_src[ip].file ? src_names[rule_src[ip].file - 1] : "";
    return rule_src[ip].line;
}
#endif

NOINLINE bool_t asm_RULE(csp_rt_t* st, int* pos, reg_t cnd, int nxt)
{
    int i = -1;
    csp_instr_t* ip = alloc_instr_ptr(st, &i, OP_RULE);
    if (pos != NULL)
	*pos = i;
#if defined(CSP_HAVE_FIRED)
    if (ip != NULL)
	rule_src_note(st, i);
#endif
    if (ip != NULL) {
	csp_instr_set_r_cnd(ip, cnd);
	csp_instr_set_r_nxt(ip, nxt);
	csp_instr_set_r_implicit(ip, st->cs->rule_implicit);   // set for bare NORMAL+ rules
	return 1;
    }
    return 0;
}

NOINLINE static bool_t asm_NEXT(csp_rt_t* st, int r)
{
    csp_instr_t* ip = alloc_instr_ptr(st, NULL, OP_NEXT);
    if (ip != NULL) {
	csp_instr_set_x_x(ip, r);
	return 1;
    }
    return 0;
}

// #in <state> block gate: reg x holds the current State (loaded just before);
// nxt is patched at #end to the distance skipping the whole block. implicit marks
// the auto NORMAL+ wrap so the listing renders the rule bare (see csp_print.c).
NOINLINE static bool_t asm_INSTATE(csp_rt_t* st, int* pos, reg_t x, int imm,
				   int implicit)
{
    csp_instr_t* ip = alloc_instr_ptr(st, pos, OP_INSTATE);
    if (ip != NULL) {
	csp_instr_set_in_x(ip, x);
	csp_instr_set_in_imm(ip, imm);
	csp_instr_set_in_nxt(ip, 0);   // patched at #end
	csp_instr_set_in_implicit(ip, implicit ? 1 : 0);
	return 1;
    }
    return 0;
}

// OR-chain gate for `#in A B C`: if State == imm, jump INTO the block. nxt is the
// forward distance to the block's first rule, patched once the chain is complete
// (csp_parse_in). The final state of the list uses asm_INSTATE (skip-if-!=), so
// the chain reads "enter if A, else enter if B, else enter if C, else skip".
NOINLINE static bool_t asm_NINSTATE(csp_rt_t* st, int* pos, reg_t x, int imm)
{
    csp_instr_t* ip = alloc_instr_ptr(st, pos, OP_NINSTATE);
    if (ip != NULL) {
	csp_instr_set_in_x(ip, x);
	csp_instr_set_in_imm(ip, imm);
	csp_instr_set_in_nxt(ip, 0);   // patched once the block's first instruction is known
	csp_instr_set_in_implicit(ip, 0);
	return 1;
    }
    return 0;
}

// Defined near csp_parse_in; used earlier by csp_parse_end and csp_parse_rule.
NOINLINE static bool_t open_in_block(csp_rt_t* st, const uint8_t* states, int ns,
				     int implicit);
NOINLINE static void close_in_block(csp_rt_t* st);

// Push an open block. Saves the STATE CONTEXT the block around us set, so the
// pop can put it back -- an `#in` inside an `#in` has to see the outer one's
// states again when it closes, and a `#when` in between must not lose them.
// It is a SCOPE too: a #local declared inside ends at its #end (see
// def_add_local). Returns 0 when the stack is full.
// The first error wins, so the caller's own (ERR_END_MISMATCH) after this one
// is not what is reported.
NOINLINE static void block_too_deep(csp_rt_t* st)
{
    if (csp_set_error(st, ERR_BLOCK_DEPTH))
	csp_set_err_arg_int(st, 0, CSP_MAX_BLOCK);
}

NOINLINE static int blk_push(csp_rt_t* st, index_t mark, uint8_t kind,
			     uint16_t line)
{
    csp_cstate_t* cs = st->cs;
    csp_block_t* b;

    if (cs->blk_depth >= CSP_MAX_BLOCK) {
	block_too_deep(st);
	return 0;
    }
    b = &cs->blk[cs->blk_depth++];
    b->mark   = mark;
    b->line   = line;
    b->kind   = kind;
    b->sdef   = (int8_t)cs->sdef;
    b->n_sdef = cs->n_sdef;
    memcpy(b->sdefv, cs->sdefv, sizeof(b->sdefv));
#if CSP_DEFINE_BYTES > 0
    b->def_mark = st->def_used;
#endif
    return 1;
}

// Close the innermost block: patch its gate to skip everything emitted since,
// and restore the state context of the one around it. ONE path for both kinds --
// the gate opcodes differ but the patch and the restore do not.
NOINLINE static void blk_pop(csp_rt_t* st)
{
    csp_block_t* b;
    csp_cstate_t* cs = st->cs;

    if (cs->blk_depth == 0)
	return;
    b = &cs->blk[--cs->blk_depth];
    // A module's mark is its OP_ENTER, which csp_parse_end patches with the body
    // length -- not a skip distance. Only a gate is patched here.
    if (b->kind != BLK_MODULE)
	csp_instr_set_in_nxt(ram_instr_at(st, b->mark), st->ps.nn - b->mark);
    cs->sdef   = b->sdef;
    cs->n_sdef = b->n_sdef;
    memcpy(cs->sdefv, b->sdefv, sizeof(b->sdefv));
#if CSP_DEFINE_BYTES > 0
    // The #local names declared inside end with it -- and a #define, which
    // lives in the same buffer. Two modules can each have a `#local Now',
    // and a rule after a #when cannot read the #local it computed.
    st->def_used = b->def_mark;
#endif
    // in_marker follows the block we are back INSIDE, not the one just closed.
    cs->in_marker = cs->blk_depth
	? st->cs->blk[cs->blk_depth - 1].mark : 0;
}

// Narrow a compiler xindex_t to the index_t a memory instruction carries, and
// emit the OP_SETO in front of it when the reference names an object.
//
// This is the ONLY place the two representations meet. An xindex_t knows which
// object it means; an index_t has a single selector bit and can only say "global"
// or "the object running". Every instruction with a mem field goes through
// asm_mem_part or asm_memi, which is what makes one funnel enough.
//
// OP_SETO is emitted IMMEDIATELY before its access and is consumed by it, so the
// two are always adjacent and there is no window for a jump to land between them.
// Can `X[i]` mean anything? Every type an array can be made of -- a subscript on
// anything else is either the buffer byte-view (handled before this is asked) or
// a mistake. One predicate so the read side and the write side, which are
// separate paths through the parser, cannot drift apart on which types they take.
static int is_subscriptable(decl_t t)
{
    return (t == DECL_VARIABLE) || (t == DECL_CONSTANT) ||
	   (t == DECL_ANALOG)   || (t == DECL_DIGITAL);
}

// Arm a runtime subscript for the access to `ix`, register r holding the
// index. asm_seto consumes it. An array counts elements; a byte view of a
// buffer (`Frame[BytePos]`, the view being the byte at position 0) counts the
// bytes it can move to without leaving the buffer, so the SETOX's one bounds
// check covers both.
//
// How many positions a subscript on declaration i can take: elements for an
// array, bytes the view can move to for a buffer byte view.
NOINLINE static uint16_t subscript_len(csp_rt_t* st, index_t i)
{
    if (decl(st, i, type) == DECL_VIEW) {
	index_t b = decl(st, i, ca_id);
	unsigned nbits = (unsigned)decl(st, b, bf_nbytes) * 8;
	unsigned end = decl(st, i, ca_bit) + GET_FIELD_LEN(decl(st, i, ca_len));
	return (uint16_t)((nbits - end) / 8 + 1);
    }
    return csp_array_len(st, i);
}

NOINLINE static void arm_subscript(csp_rt_t* st, reg_t r, xindex_t ix)
{
    st->cs->arr_reg  = r;
    st->cs->arr_bits = (decl(st, XIDX(ix), type) == DECL_VIEW) ? 8 : 0;
    st->cs->arr_len  = subscript_len(st, XIDX(ix));
}

NOINLINE static bool_t asm_seto(csp_rt_t* st, xindex_t mem, index_t* out)
{
    unsigned m = XOBJ(mem);

    // A pending `A[expr]` subscript, consumed here for the same reason OP_SETO
    // is emitted here: the base-setting instruction has to sit IMMEDIATELY in
    // front of its access, and this is the one funnel every mem instruction
    // passes through. The access must read CURRENT-relative for the base to
    // apply, whatever the reference's own selector said.
    if (st->cs->arr_len > 0) {
	csp_instr_t* ip;
	uint8_t  r = st->cs->arr_reg;
	uint16_t l = st->cs->arr_len;
	uint8_t  b = st->cs->arr_bits;
	st->cs->arr_len = 0;                // one-shot: cleared before we can fail
	// A byte of a buffer leaves the base alone -- the runtime moves the
	// view instead -- so the access keeps its own selector.
	*out = b ? MAKE_INDEX(m ? CURRENT : GLOBAL, XIDX(mem))
		 : MAKE_INDEX(CURRENT, XIDX(mem));
	if ((ip = alloc_instr_ptr(st, NULL, OP_SETOX)) == NULL)
	    return 0;
	csp_instr_set_ox_x(ip, r);
	csp_instr_set_ox_len(ip, l);
	csp_instr_set_ox_bits(ip, b ? 1 : 0);
	// bits: the stride is in bits; else declarations per element (scalar
	// array: 1)
	csp_instr_set_ox_stride(ip, b ? b : 1);
	return 1;
    }
    *out = MAKE_INDEX(m ? CURRENT : GLOBAL, XIDX(mem));
    if ((m == XOBJ_GLOBAL) || (m == XOBJ_CURRENT))
	return 1;
    {
	csp_instr_t* ip = alloc_instr_ptr(st, NULL, OP_SETO);
	if (ip == NULL)
	    return 0;
	csp_instr_set_o_obj(ip, m);
    }
    return 1;
}


// Immediate mode (`> expr` at the prompt, and the ev fold) EXECUTES instead of
// emitting, so there is no instruction stream to put an OP_SETO into. Bind the
// object exactly as OP_SETO would, run the value op, put the context back.
typedef struct { uint8_t cur; index_t cbase; } ctx_save_t;

static index_t ctx_enter(csp_rt_t* st, xindex_t ix, ctx_save_t* sv)
{
    unsigned m = XOBJ(ix);
    sv->cur   = st->cur;
    sv->cbase = st->cbase;
    if ((m != XOBJ_GLOBAL) && (m != XOBJ_CURRENT))
	csp_ctx_set(st, m);
    return MAKE_INDEX(m ? CURRENT : GLOBAL, XIDX(ix));
}

static void ctx_leave(csp_rt_t* st, const ctx_save_t* sv)
{
    st->cur   = sv->cur;
    st->cbase = sv->cbase;
}

NOINLINE static bool_t asm_mem_part(csp_rt_t* st, opcode_t op, reg_t x,
				 xindex_t mem, csp_part_t part)
{
    csp_instr_t* ip;
    index_t m;
    if (!asm_seto(st, mem, &m))
	return 0;
    ip = alloc_instr_ptr(st, NULL, op);
    if (ip != NULL) {
	csp_instr_set_m_y(ip, part);
	csp_instr_set_m_x(ip, x);
	csp_instr_set_m_mem(ip, m);
	return 1;
    }
    return 0;
}

NOINLINE static bool_t asm_memi(csp_rt_t* st, opcode_t op, reg_t x,
				xindex_t mem, int8_t imm)
{
    csp_instr_t* ip;
    index_t m;
    if (!asm_seto(st, mem, &m))
	return 0;
    ip = alloc_instr_ptr(st, NULL, op);
    if (ip != NULL) {
	csp_instr_set_mi_x(ip, x);
	csp_instr_set_mi_imm(ip, imm);
	csp_instr_set_mi_mem(ip, m);
	return 1;
    }
    return 0;
}

// Unused since State gating left the rule body (rule_state / dispatch). Kept for
// the planned `<var> == <tiny const>` -> OP_EQI peephole. OP_EQI itself is still
// evaluated, listed and graphed -- just no longer emitted.
#if 0
NOINLINE static bool_t asm_EQI(csp_rt_t* st, reg_t x, index_t mem, int8_t imm)
{
    return asm_memi(st, OP_EQI, x, mem, imm);
}
#endif

// STI: store a small immediate to memory in one instruction (mirror of EQI).
// x is the register the rule's NEXT points at -- STI never writes it at runtime,
// so it stays a dead slot used only to render the rule body in disassembly.
NOINLINE static bool_t asm_STI(csp_rt_t* st, reg_t x, xindex_t mem, int8_t imm)
{
    return asm_memi(st, OP_STI, x, mem, imm);
}

// A plain (non-part, non-reactive) store of a small signed-8-bit integer
// immediate can collapse LI+ST into a single STI. Keeps state assignments and
// other small constants to one instruction and one disassembly hit.
static int fits_sti(opcode_t op, const rentry_t* r)
{
    return (op == OP_ST) && r->I && (r->vt != V_FLOAT) &&
	(r->val.i >= TINY_MIN) && (r->val.i <= TINY_MAX);
}

NOINLINE static bool_t asm_mem(csp_rt_t* st, opcode_t op, reg_t x, xindex_t mem)
{
    return asm_mem_part(st, op, x, mem, PART_VAL);
}

NOINLINE static bool_t asm_imm(csp_rt_t* st, opcode_t op, reg_t x, int16_t imm)
{
    csp_instr_t* ip = alloc_instr_ptr(st, NULL, op);
    if (ip != NULL) {    
	csp_instr_set_i_x(ip, x);
	csp_instr_set_i_imm(ip, imm);
	return 1;
    }
    return 0;
}

NOINLINE static bool_t asm_LI(csp_rt_t* st, reg_t x, int16_t imm)
{
    return asm_imm(st, OP_LI, x, imm);
}

NOINLINE static bool_t asm_LIU(csp_rt_t* st, reg_t x, uint16_t imm)
{
    return asm_imm(st, OP_LIU, x, (int16_t)imm);
}

NOINLINE static bool_t asm_LIH(csp_rt_t* st, reg_t x, uint16_t imm)
{
    return asm_imm(st, OP_LIH, x, (int16_t)imm);
}

// The high half of an IEEE float; lz: the low half is 0 and this is all of it.
NOINLINE static bool_t asm_LIFH(csp_rt_t* st, reg_t x, uint16_t imm, int lz)
{
    csp_instr_t* ip = alloc_instr_ptr(st, NULL, OP_LIFH);
    if (ip != NULL) {
	csp_instr_set_i_x(ip, x);
	csp_instr_set_i_lz(ip, lz ? 1 : 0);
	csp_instr_set_i_imm(ip, (int16_t)imm);
	return 1;
    }
    return 0;
}


// Smart load: choose LI, LIU, or LIU+LIH based on value
NOINLINE static bool_t csp_load_int(csp_rt_t* st, reg_t x, ivalue_t val)
{
    if ((val >= -32768) && (val <= 32767)) {
	return asm_LI(st, x, (int16_t)val);
    }
    else {
	uint32_t uval = (uint32_t)val;
	if (!asm_LIU(st, x, (uint16_t)(uval & 0xFFFF)))
	    return 0;
	if (uval > 0xFFFF) {
	    if (!asm_LIH(st, x, (uint16_t)(uval >> 16)))
		return 0;
	}
	return 1;
    }
    return 0;
}

NOINLINE static bool_t csp_load_uint(csp_rt_t* st, reg_t x, uvalue_t val)
{
    if (val <= 32767) {
	return asm_LI(st, x, (int16_t)val);
    }
    else if (val <= 0xFFFF) {
	return asm_LIU(st, x, (uint16_t)val);
    }
    else {
	if (!asm_LIU(st, x, (uint16_t)(val & 0xFFFF)))
	    return 0;
	return asm_LIH(st, x, (uint16_t)(val >> 16));
    }
}

// A float constant: its IEEE bits (what every compile-time float is), loaded
// the same on every node -- OP_LIFH makes the node's own float of them. 0.0 is
// the same word in both formats and an LI.
NOINLINE static bool_t csp_load_float(csp_rt_t* st, reg_t x, uint32_t bits)
{
    if (bits == 0)
	return asm_LI(st, x, 0);
    if ((bits & 0xFFFF) == 0)
	return asm_LIFH(st, x, (uint16_t)(bits >> 16), 1);
    if (!asm_LIU(st, x, (uint16_t)(bits & 0xFFFF)))
	return 0;
    return asm_LIFH(st, x, (uint16_t)(bits >> 16), 0);
}

static int asm_ARG(csp_rt_t* st, reg_t x, int16_t i)
{
    return asm_imm(st, OP_ARG, x, i);
}

NOINLINE static bool_t asm_alu(csp_rt_t* st, opcode_t op,
			       reg_t x, reg_t y, reg_t z, int uns, int swap)
{
    csp_instr_t* ip;
    // OP_GT and friends live above the 6-bit field and must have been mirrored
    // by now (see mirror_op). Encoding one would truncate it into an unrelated
    // opcode -- 64 becomes OP_NOP -- and the rule would quietly compute nothing.
    if (op >= OP_AVAIL) {
	csp_set_error(st, ERR_SYNTAX);
	return 0;
    }
    ip = alloc_instr_ptr(st, NULL, op);
    if (ip != NULL) {
	csp_instr_set_a_x(ip, x);
	csp_instr_set_a_y(ip, y);
	csp_instr_set_a_z(ip, z);
	csp_instr_set_a_u(ip, (uns != 0));
	csp_instr_set_a_swap(ip, (swap != 0));
	return 1;
    }
    return 0;
}

NOINLINE static bool_t asm_CALL(csp_rt_t* st, reg_t x, int func_idx, int is_user, uint16_t argcode)
{
    csp_instr_t* ip = alloc_instr_ptr(st, NULL, OP_CALL);    
    if (ip != NULL) {
	csp_instr_set_f_x(ip, x);
	csp_instr_set_f_idx(ip, func_idx);
	csp_instr_set_f_usr(ip, is_user);
	csp_instr_set_f_avt(ip, argcode);
	return 1;
    }
    return 0;
}

NOINLINE static bool_t asm_ENTER(csp_rt_t* st, int* pos, int n, index_t mx)
{
    csp_instr_t* ip = alloc_instr_ptr(st, pos, OP_ENTER);        
    if (ip != NULL) {
	csp_instr_set_e_num(ip, n);
	csp_instr_set_e_mx(ip, mx);
	return 1;
    }
    return 0;
}

NOINLINE static bool_t asm_LEAVE(csp_rt_t* st, int* pos, int n, index_t mx)
{
    csp_instr_t* ip = alloc_instr_ptr(st, pos, OP_LEAVE);
    if (ip != NULL) {
	csp_instr_set_v_num(ip, n);
	csp_instr_set_v_mx(ip, mx);
	return 1;
    }
    return 0;
}

NOINLINE static bool_t asm_NEW(csp_rt_t* st, unsigned ent, index_t obj)
{
    csp_instr_t* ip = alloc_instr_ptr(st, NULL, OP_NEW);
    if (ip != NULL) {
    // n.ent is gone: the entry point lives in the module declaration, where it
    // is a full index_t. See csp_instr_new_t.
	csp_instr_set_n_obj(ip, obj);
	return 1;
    }
    return 0;
}

static bool_t asm_bop(csp_rt_t* st, opcode_t op, index_t x ,index_t y, index_t z,
		      int uns, int swap)
{
    return asm_alu(st, op, x, y, z, uns, swap);
}

static bool_t asm_uop(csp_rt_t* st, opcode_t op, index_t x, index_t y)
{
    return asm_alu(st, op, x, y, 0, 0, 0);
}

static bool_t asm_CVTIF(csp_rt_t* st, index_t x, index_t y)
{
    return asm_uop(st, OP_CVTIF, x, y);
}

static bool_t asm_CVTFI(csp_rt_t* st, index_t x, index_t y)
{
    return asm_uop(st, OP_CVTFI, x, y);
}

static bool_t asm_MOV(csp_rt_t* st, reg_t x, reg_t y)
{
    return asm_uop(st, OP_MOV, x, y);
}

static bool_t asm_AND(csp_rt_t* st, reg_t x, reg_t y, reg_t z)
{
    return asm_bop(st, OP_AND, x, y, z, 0, 0);
}

#if 0
// Unused since State gating moved out of the rule body (rule_state / dispatch).
// Kept for the planned `<var> == <tiny const>` -> EQI peephole, which will want
// these register-form compares again.
static bool_t asm_EQEQ(csp_rt_t* st, reg_t x, reg_t y, reg_t z)
{
    return asm_bop(st, OP_EQEQ, x, y, z, 0, 0);
}
static bool_t asm_OR(csp_rt_t* st, reg_t x, reg_t y, reg_t z)
{
    return asm_bop(st, OP_OR, x, y, z, 0, 0);
}
NOINLINE static bool_t asm_NOP(csp_rt_t* st)
{
    return (alloc_instr_ptr(st, NULL, OP_NOP) != NULL);
}
#endif

// Map a name after '.' to a part selector, PART_LAST if it is not a part.
// Parts are ordinary words disambiguated by position (obj.field wins in code).
NOINLINE csp_part_t part_from_tstr(const tstr_t* s)
{
    switch(s->len) {
    case 2:
	if (ro_memcmp(s->ptr, s_id, 2) == 0)     return PART_ID;
	if (ro_memcmp(s->ptr, s_rx, 2) == 0)     return PART_RX;
	if (ro_memcmp(s->ptr, s_tx, 2) == 0)     return PART_TX;
	break;
    case 3:
	if (ro_memcmp(s->ptr, s_pin, 3) == 0)    return PART_PIN;
	if (ro_memcmp(s->ptr, s_dir, 3) == 0)    return PART_DIR;
	if (ro_memcmp(s->ptr, s_dlc, 3) == 0)    return PART_DLC;
	if (ro_memcmp(s->ptr, s_len, 3) == 0)    return PART_LEN;
	if (ro_memcmp(s->ptr, s_pwm, 3) == 0)    return PART_PWM;
	break;
    case 4:
	if (ro_memcmp(s->ptr, s_port, 4) == 0)   return PART_PORT;
	break;
    case 5:
	if (ro_memcmp(s->ptr, s_value, 5) == 0)  return PART_VAL;
	if (ro_memcmp(s->ptr, s_fired, 5) == 0)  return PART_FIRED;
	break;
    case 6:
	if (ro_memcmp(s->ptr, s_endian, 6) == 0) return PART_ENDIAN;
	if (ro_memcmp(s->ptr, s_period, 6) == 0) return PART_PERIOD;
	if (ro_memcmp(s->ptr, s_pullup, 6) == 0) return PART_PULLUP;
	break;
    case 8:
	if (ro_memcmp(s->ptr, s_pulldown, 8) == 0) return PART_PULLDOWN;
	break;
    default:
	break;
    }
    return PART_LAST;
}

// The part a token after a `.` names.
//
// Not every part name arrives as a WORD. pullup, pulldown and pwm are also
// DECLARATION OPTIONS (`#digital B in 2 pullup`), so the tokenizer hands them
// back as keywords -- and the `.part` branches, which all tested for WORD, never
// looked at them. `D.pullup = 1` parsed, wrote nothing and read back 0 with no
// complaint. endian is not an option keyword, which is why it always worked and
// hid the shape of the bug.
NOINLINE csp_part_t part_from_token(const token_t* t)
{
    switch (t->t) {
    case T_PULLUP:   return PART_PULLUP;
    case T_PULLDOWN: return PART_PULLDOWN;
    case T_PWM:      return PART_PWM;
    case WORD:       return part_from_tstr(&t->v.str);
    default:         return PART_LAST;
    }
}


// Returns the RODATA name as-is. It used to hand back a tstr_t pointing at the
// same flash bytes, which csp_set_err_arg_tstr then memcpy'd -- the wrong
// address space on AVR. Flash names go through csp_set_err_arg_rostr instead.
static rostring_t decl_type_name(decl_t type)
{
    switch(type) {
    case DECL_VARIABLE: return ros_variable;
    case DECL_CONSTANT: return ros_constant;
    case DECL_MODULE:   return ros_module;
    case DECL_END:      return ros_end;
    case DECL_OBJECT:   return ros_object;
    case DECL_TIMER:    return ros_timer;
    case DECL_DIGITAL:  return ros_digital;
    case DECL_ANALOG:   return ros_analog;
    case DECL_FIELD:    return ros_field;
    case DECL_BUFFER:   return ros_buffer;
    case DECL_ROUTE:    return ros_route;
    case DECL_STATES:   return ros_states;	
    default:            return ros_undefined;
    }
}

// Symbol-table helpers that only the compiler uses. They lived in csp_rt.c
// because that is where everything lived; nothing in the runtime calls them.
NOINLINE index_t lookup_const(csp_rt_t* st, vtype_t vt, value_t v)
{
    index_t i;
    for (i = 0; i < st->ps.nd; i++) {
	csp_decl_t d;
	csp_load_decl(st, i, &d);
	if ((csp_decl_get_type(&d) == DECL_CONSTANT) && (vt == csp_decl_get_vt(&d))) {
	    if (decl(st, i, cn_init).u == v.u)  // binary compare!
		return MAKE_INDEX(0,i);
	}
    }
    return BAD_INDEX;
}
// NULL, not an empty tstr_t. csp_new_decl tests the POINTER: NULL leaves
// name = 0, which every reader already understands as "no name"
// (lookup_decl_in skips it, decl_name_len returns 0). An empty tstr_t instead
// ALLOCATES a zero-length string -- one length byte of a 512-byte table, for a
// name nothing can ever ask for.
NOINLINE index_t new_signed_const(csp_rt_t* st, ivalue_t v)
{
    index_t ix;
    int i;
    if ((ix = csp_new_decl(st, NULL, DECL_CONSTANT,0)) == BAD_INDEX)
	return BAD_INDEX;
    i = INDEX(ix);
    csp_decl_set_cn_init(ram_decl_at(st,i), (value_t){ .i = v });
    return ix;
}
// Lookup for DECLARING a name: only the scope the new decl lands in. A module
// member may shadow a global -- otherwise adding a global later would break
// every module that happens to use that name.
NOINLINE index_t csp_lookup_decl_local(csp_rt_t* st, const tstr_t* name)
{
    int start = (st->cs->mdef != BAD_INDEX) ? INDEX(st->cs->mdef)+1 : 0;
    return lookup_decl_in(st, name, start, st->ps.nd);
}
// new uniq declaration
NOINLINE index_t csp_new_udecl(csp_rt_t* st, const tstr_t* name, decl_t type)
{
    index_t ix;
    
    if ((ix = csp_lookup_decl_local(st, name)) != BAD_INDEX) {
	if (csp_set_error(st, ERR_ALREADY_DEFINED)) {
	    rostring_t typ = ros_name;
	    if (decl(st,ix,type) == type)
		typ = decl_type_name(type);
	    csp_set_err_arg_rostr(st, 0, typ);
	    csp_set_err_arg_tstr(st, 1, name);
	}
	return BAD_INDEX;
    }
    return csp_new_decl(st, name, type, 0);
}
// True when decl `di` belongs to the module body currently being parsed. Used
// to decide whether a name resolves to a per-instance member (which has to be
// addressed CURRENT-relative) or to a global (which must NOT be).
NOINLINE int is_module_local(csp_rt_t* st, xindex_t di)
{
    return (st->cs->mdef != BAD_INDEX) && ((int)XIDX(di) > (int)INDEX(st->cs->mdef));
}

// The declaration keyword table. Compiler-only: nothing else looks a
// declaration name up. Rows generated from utils/syntax.terms, which also
// generates the dtok_t enum indexing them -- D_UART and D_SOCKET are
// enum members with no row, and stay that way so D_LAST does not move.
const op_entry_t decl_table[] RODATA = {
    CSP_DECL_TABLE
};

static int find_decl_entry(const char* name, int namelen)
{
    return find_op_entry(decl_table, sizeof(decl_table)/sizeof(decl_table[0]),
			 name, namelen);
}

// decl_table lives in RODATA. On AVR that is PROGMEM, so `decl_table[i].code`
// does NOT read the table -- it reads DATA space at the table's flash address,
// which on a mega lands inside CandySpeak's own arena. The byte found there
// changes with the program, the pool layout and every size change, so the
// dispatch worked or failed by luck. Every other reader of these tables already
// goes through ro_byte (op_table_tok, op_table_arity, ...); this one did not.
static int8_t decl_table_code(int i)
{
    return (int8_t)ro_byte(&decl_table[i].code);
}

NOINLINE static int dec(int c)
{
    if ((c >= '0') && (c <= '9'))
	return (c - '0');
    return 0;
}

NOINLINE static int hex(int c)
{
    if ((c >= '0') && (c <= '9'))
	return (c - '0');
    if ((c >= 'a') && (c <= 'f'))
	return (c - 'a')+10;
    if ((c >= 'A') && (c <= 'F'))
	return (c - 'A')+10;
    return 0;
}

#define TOK(x) do { tok = (x); goto done; } while(0)
#define SYM(x,p,l) do { \
	tok = (x); \
	val.str.ptr=(p);	    \
	val.str.len=(l); \
	goto done;	 \
    } while(0)
#define TOK_INT(y) do { tok = INT; val.val.i = (y); goto done; } while(0)
#define TOK_FLT(y) do { tok = FLT; val.val.u = (y); goto done; } while(0)

// One octet of a dotted quad: at most three digits, value 0..255, -1 if it is
// neither. The digit CAP is what keeps a silly literal from wrapping into a
// value that passes the range test by accident.
static int scan_octet(char** sp)
{
    char* s = *sp;
    int v = 0;
    int nd = 0;

    while (ISDIGIT(*s)) {
	v = v*10 + dec(*s++);
	if (++nd > 3)
	    return -1;
    }
    *sp = s;
    return (v > 255) ? -1 : v;
}

NOINLINE static int csp_next_token(csp_rt_t* st, char* str, token_t* tp)
{
    char* str0 = str;
    int c;
    int sign = 1;
    tok_t tok;
    tokval_t val;
next:
    c = *str++;
    switch(c) {
    case '\0': str--; TOK(NONE);
    case ' ':
    case '\t': goto next;
    case '\r':
	if (*str == '\n') {
	    str++; TOK(NEWLINE);
	}
	TOK(NEWLINE);
    case '\n': TOK(NEWLINE);
    case ',': TOK(COMMA);
    // '..' is ONE token. Scanned as two DOTs it had to be matched as two, and a
    // pattern cannot capture "the range appeared" from a pair -- pat_body
    // captured the first dot and matched the second, which works but means the
    // grammar cannot say `..` where it means `..`. It also cost a token slot of
    // MAX_LINE_TOKENS (24 embedded) per range.
    //
    // A float never reaches here: `1.5` is consumed inside the number scan, so
    // `1..5` is INT DOTDOT INT and `1.5` is one FLT.
    case '.':
	if (*str == '.') {
	    str++;
	    TOK(DOTDOT);
	}
	TOK(DOT);
    case ':': TOK(COLON);
    case '#': TOK(HASH);
    case '?': TOK(QUEST);
    case '*': TOK(ASTERISK);
    case '/':
	if (*str == '/') {
	    // Skip to end of line and CONSUME the terminator, the way every other
	    // token does -- `case '\n'` above is reached with the character
	    // already past. Leaving it here returned a NEWLINE token without
	    // eating the newline, so csp_parse's loop scanned the same line end a
	    // second time and bumped ps.line twice. That is why a syntax error in
	    // a commented file reported a line number one PER COMMENT too high.
	    str++;
	    while(*str) {
		if (*str == '\n') {
		    str++;
		    TOK(NEWLINE);
		}
		if (*str == '\r') {
		    str++;
		    if (*str == '\n')
			str++;
		    TOK(NEWLINE);
		}
		str++;
	    }
	    TOK(NEWLINE);
	}
	else {
	    TOK(SLASH);
	}
    case '%': TOK(PERCENT);
    case '&':
	switch(*str) {
	case '&': str++; TOK(AMPAMP);
	default: TOK(AMP);
	}
	break;
    case '|':
	switch(*str) {
	case '|': str++; TOK(BARBAR);
	default: TOK(BAR);
	}
	break;
    case '^': TOK(CIRC);
    case '~': TOK(TILDE);
    case '!':
	switch(*str) {
	case '=': str++; TOK(NEQ);
	default: TOK(EXCLAMATION);
	}
	break;
    case '=':
	switch(*str) {
	case '=': str++; TOK(EQEQ);
	default: TOK(EQ);
	}
	break;
    case '<':
	switch(*str) {
	case '=': str++; TOK(LTEQ);
	case '<': str++; TOK(LTLT);
	case '-': str++; TOK(RIMP);
	default: TOK(LT);
	}
	break;
    case '>':
	switch(*str) {
	case '=': str++; TOK(GTEQ);
	case '>': str++; TOK(GTGT);
	default: TOK(GT);
	}
	break;
    case '[': TOK(LB);
    case ']': TOK(RB);
    case '{': TOK(LBRACE);
    case '}': TOK(RBRACE);
    case '(': TOK(LP);
    case ')': TOK(RP);
    case '"': {
	char* qstr = str;  // point to first string char
	char* dst = str;
	int c;
	int len = 0;
	while((c = *str++) && (c != '"')) {
	    if (c == '\\') {
		switch((c=*str++)) {
		case 'a': c = '\a'; break;
		case 'b': c = '\b'; break;
		case 'e': c = '\e'; break;
		case 'f': c = '\f'; break;
		case 'n': c = '\n'; break;
		case 'r': c = '\r'; break;
		case 't': c = '\t'; break;
		case 'v': c = '\v'; break;
		default: break;
		}
	    }
	    *dst++ = c;
	    len++;
	}
	SYM(STR, qstr, len);
    }
    case '-':
	TOK(MINUS);
    case '+':
	TOK(PLUS);
    default:
	if (ISDIGIT(c))
	    goto number;
	else if (ISALPHA(c)) {
	    char *name = str-1;
	    int len = 1;
	    int i;
	    while (ISALPHA(*str) || ISDIGIT(*str) || (*str == '_') ) {
		str++;
		len++;
	    }
	    if (len > MAX_NAME_LEN) {
		if (csp_set_error(st, ERR_NAME_TOO_LONG)) {
		    csp_set_err_arg_int(st, 0, len);
		    // the limit as an ARG, so the text can live in strings.tab
		    // (it used to be pasted in with stringify(MAX_NAME_LEN))
		    csp_set_err_arg_int(st, 1, MAX_NAME_LEN);
		}
		return -1; // fixme set error code
	    }
	    // A keyword carries its TEXT too. It costs nothing (tokval_t is a
	    // union and a keyword has no value to lose) and it is what lets
	    // csp_scan_line turn one back into a WORD after a dot -- see there.
	    if ((i = find_tok_entry(name,len)) >= 0)
		SYM(op_table_tok(i), name, len);
	    SYM(WORD, name, len);
	}
	// `$3': a #local with no name of its own. A local's name is not kept
	// in the image, so /list says it by its number. The same word the
	// Erlang scanner takes, so a program read off a node parses (candid).
	else if ((c == '$') && ISDIGIT(*str)) {
	    char *name = str-1;
	    int len = 1;
	    while (ISDIGIT(*str)) {
		str++;
		len++;
	    }
	    SYM(WORD, name, len);
	}
	// A bare `_' is a hole: a half-written program saved as it is (caned).
	// It parses on the host, and nothing compiles it.
	else if ((c == '_') && !ISALPHA(*str) && !ISDIGIT(*str) && (*str != '_'))
	    csp_set_error(st, ERR_HOLE);
	else if (csp_set_error(st, ERR_BAD_CHAR))
	    csp_set_err_arg_int(st, 0, c);
	return -1;
    number:
	if ((c == '0') && (*str == 'x')) {
	    // Accumulate the bit pattern in uint32 -- 0xFFFFFFFF is the idiom for
	    // an all-ones mask (== -1 as int32), and unsigned wrap is defined
	    // where signed overflow would be UB. Reject past 32 significant bits.
	    uint32_t uv = 0;
	    int ndig = 0;
	    str++;
	    while(ISXDIGIT(*str)) {
		uv = uv*16 + hex(*str++);
		if (++ndig > 8) {
		    csp_set_error(st, ERR_NUMBER_RANGE);
		    return -1;
		}
	    }
	    TOK_INT((ivalue_t)uv * sign);
	}
	if (ISDIGIT(c)) {
	    // Accumulate in uint64 so the running value never overflows during
	    // the scan (v*10 in int32 is UB past 2^31). Range is checked against
	    // the target type once the whole number -- and whether it is a float
	    // -- is known.
	    uint64_t uv = dec(c);
	    while(ISDIGIT(*str)) {
		uv = uv*10 + dec(*str++);
		if (uv > 0xffffffffULL) {  // far past any target range; stop early
		    csp_set_error(st, ERR_NUMBER_RANGE);
		    return -1;
		}
	    }
	    // A '.' FOLLOWED BY A DIGIT is either a fraction or the second part
	    // of a dotted quad, and nothing here can tell which until the SECOND
	    // dot: `1.2` is a float and `1.2.3.4` is an address. So the part
	    // after the first dot is scanned ONCE, into numer/denom, and the
	    // branch is taken after looking one dot further.
	    //
	    // `..` is untouched by all of this: the test is on a DIGIT after the
	    // dot, so `0..15` still scans as INT DOTDOT INT -- which is what a
	    // bit range depends on, and what makes `1.2.3.4..5` terminate at the
	    // right place.
	    if ((str[0] == '.') && ISDIGIT(str[1])) {
		uint32_t denom = 1;
		uint32_t numer = 0;

		str++;
		while(ISDIGIT(*str)) {
		    numer = numer*10 + dec(*str++);
		    denom *= 10;
		}
		// A THIRD part: this is an address, not a number. 1.2.3.4 is
		// another spelling of 0x01020304 and takes the same path a hex
		// literal takes -- the bit pattern, uint32, no int32 range check
		// (192.168.1.2 is 0xC0A80102, which is negative as an int32 and
		// is meant to be the same bit pattern the hex form gives).
		if ((str[0] == '.') && ISDIGIT(str[1])) {
		    int q3, q4;

		    str++;
		    q3 = scan_octet(&str);
		    // Three parts is not an address. Saying so is the point:
		    // `1.2.3` used to scan as FLT DOT INT and die later as a
		    // syntax error pointing at the dot.
		    if (!((str[0] == '.') && ISDIGIT(str[1]))) {
			csp_set_error(st, ERR_BAD_IPV4);
			return -1;
		    }
		    str++;
		    q4 = scan_octet(&str);
		    // denom bounds part two to three digits, so numer is exact.
		    if ((q3 < 0) || (q4 < 0) || (uv > 255) ||
			(numer > 255) || (denom > 1000) ||
			((str[0] == '.') && ISDIGIT(str[1]))) {
			csp_set_error(st, ERR_BAD_IPV4);
			return -1;
		    }
		    TOK_INT((ivalue_t)(((uint32_t)uv << 24) |
				       (numer << 16) |
				       ((uint32_t)q3 << 8) | (uint32_t)q4));
		}
		// A float literal is its IEEE bits, correctly rounded, on every
		// node: what an image carries (ROM format 23), so a program means
		// the same wherever it was compiled. A Q16.16 node cannot hold an
		// integer part past 32767, and says so rather than wrap.
#if FVALUE_IS_FIXPOINT
		if (uv > 32767) {
		    csp_set_error(st, ERR_NUMBER_RANGE);
		    return -1;
		}
#endif
		{
		    uint32_t b = fix_ieee_decimal((uint32_t)uv, numer, denom);
		    TOK_FLT(sign < 0 ? (b ^ 0x80000000UL) : b);
		}
	    }
	    // Integer literal: must fit int32 (a leading '-' is a separate token,
	    // so the literal itself is non-negative). Reject anything larger than
	    // INT32_MAX rather than emit a silently wrapped value.
	    if (uv > 2147483647ULL) {
		csp_set_error(st, ERR_NUMBER_RANGE);
		return -1;
	    }
	    TOK_INT((ivalue_t)uv * sign);
	}
	return -1;
    }
done:
    tp->t = tok; tp->v = val;
    return str - str0;
}

// scan one line of tokens
NOINLINE int csp_scan_line(csp_rt_t* st, char* str, token_t* tv, size_t* num_toks)
{
    char* str0 = str;
    size_t i;
    size_t max_toks = *num_toks;

    i = 0;
    while(i < max_toks) {
	int n = csp_next_token(st, str, &tv[i]);
	if (n < 0)
	    return -1;
	str += n;
	if ((tv[i].t == NEWLINE) || (tv[i].t == NONE)) {
	    *num_toks = i;
	    return str-str0;
	}
	// pullup, pulldown and pwm are DECLARATION OPTIONS (`#digital B in 2
	// pullup`), so the tokenizer hands them back as keywords -- and every
	// `.part` path, in the expression parser and in the grammar patterns
	// alike, is written against WORD. `D.pullup = 1` therefore parsed as a
	// rule, wrote nothing and read back 0 with no complaint.
	//
	// Retagged HERE rather than fixed in each consumer: after a dot, an
	// option keyword can only be a part name -- there is no production where
	// `.` is followed by one meaning anything else -- so one rule at the
	// scanner serves pmatch and the expression parser both. endian is not an
	// option keyword, which is why it always worked and hid the shape of it.
	if ((i > 0) && (tv[i-1].t == DOT) &&
	    ((tv[i].t == T_PULLUP) || (tv[i].t == T_PULLDOWN) ||
	     (tv[i].t == T_PWM)))
	    tv[i].t = WORD;
	i++;
    }
    // The limit itself is the useful half of the message: "too complex" without
    // a number gives no idea how much to split off.
    if (csp_set_error(st, ERR_TOO_MANY_TOKENS))
	csp_set_err_arg_int(st, 0, MAX_LINE_TOKENS);
    return -1;
}

void csp_pstate_save(csp_rt_t* st, csp_pmark_t* pm)
{
    csp_cstate_t* cs = st->cs;
    pm->ps          = st->ps;
    pm->mdef        = cs->mdef;
    pm->ent         = cs->ent;
    pm->sdef        = cs->sdef;
    pm->in_marker   = cs->in_marker;
    pm->blk_depth   = cs->blk_depth;
    pm->save_sx     = cs->save_sx;
    pm->sx          = cs->sx;
    pm->cur         = st->cur;
    pm->n_rule_emit = st->n_rule_emit;
}

// Rewind to a mark. Dropping nn/nd/nq/ns/strp back un-writes whatever the
// failed parse emitted: the slots are simply reused by the next parse. Only
// the cursors need explicit restoring.
void csp_pstate_restore(csp_rt_t* st, csp_pmark_t* pm)
{
    csp_cstate_t* cs = st->cs;
    // Keep the diagnostics: err/err_args/err_strp describe why we are rewinding
    // and the caller has not necessarily reported them yet. Restoring them would
    // reset err to ERR_OK and the failure would print as "ok".
    csp_err_t err = st->ps.err;
    uintptr_t a0 = st->ps.err_args[0];
    uintptr_t a1 = st->ps.err_args[1];
    uintptr_t a2 = st->ps.err_args[2];
    uint32_t esp = st->ps.err_strp;
    uint16_t line = st->ps.line;

    st->ps          = pm->ps;  // restore
    st->ps.err      = err;
    st->ps.err_args[0] = a0;
    st->ps.err_args[1] = a1;
    st->ps.err_args[2] = a2;
    st->ps.err_strp = esp;
    st->ps.line     = line;   // but keep line
    cs->mdef        = pm->mdef;
    cs->ent         = pm->ent;
    cs->sdef        = pm->sdef;
    cs->in_marker   = pm->in_marker;
    cs->blk_depth   = pm->blk_depth;
    cs->save_sx     = pm->save_sx;
    cs->sx          = pm->sx;
    st->cur         = pm->cur;
    st->n_rule_emit = pm->n_rule_emit;
}

NOINLINE static void alloc_init(reg_allocator_t* ap)
{
    int i;
    for (i = 0; i < MAX_REGS; i++) {
	ap->free_regs[i] = i;
	ap->rmap[i] = BAD_INDEX;
    }
    ap->top = 0;
}

NOINLINE static int alloc_reg(csp_rt_t* st)
{
    reg_allocator_t* ap;
    if ((ap = st->cs->ap) != NULL) {
	int r = ap->free_regs[ap->top++];
	ap->rmap[r] = BAD_INDEX;
	return r;
    }
    return 0;
}

NOINLINE static void free_reg(csp_rt_t* st, int r)
{
    reg_allocator_t* ap;
    if ((ap = st->cs->ap) != NULL) {
	index_t ix;
	ap->free_regs[--ap->top] = r;
	if ((ix = ap->rmap[r]) != BAD_INDEX) {
	    ap->rmap[r] = BAD_INDEX;
	    if (INDEX(ix) >= st->rom_nd)   // is_mapped cache is RAM-only
		csp_decl_set_is_mapped(ram_decl_at(st,INDEX(ix)), 0);
	}
    }
}

// load immedate value.
NOINLINE static bool_t csp_load_value(csp_rt_t* st, reg_t x, vtype_t vt, value_t val)
{
    switch(vt) {
    case V_INDEX:
    case V_TIMER:
    case V_DIGITAL:
    case V_ANALOG:
    case V_FIELD:
	// indices are unsigned MAKE_INDEX values: a CURRENT-relative index can
	// exceed int16 positive range, so load unsigned (LIU) -- a signed LI
	// would store it negative and misrender on disassembly.
	return csp_load_uint(st, x, val.u);
    case V_INTEGER:
	return csp_load_int(st, x, val.i);
    case V_UNSIGNED:
	return csp_load_uint(st, x, val.u);
    case V_FLOAT:
	return csp_load_float(st, x, val.u);
    case V_STRING:
	return asm_LI(st, x, val.s);  // load string index
    default:
	return 0;
    }
}

// Add unique variable to var list (for <- parsing)
NOINLINE static void add_var(csp_cstate_t* cs, xindex_t ix)
{
    if (cs->rimp) {  // only when in RHS in expression x <- a+b+c
	int i;
	for (i = 0; i < cs->nvar; i++)
	    if (cs->var[i] == ix) return;  // already in list
	if (cs->nvar < MAX_VARREFS)
	    cs->var[cs->nvar++] = ix;
    }
}

// Map declaration (variable/constant/digital...)
NOINLINE int map_reg(csp_rt_t* st, xindex_t ix)
{
    reg_allocator_t* ap;
    int dst;
    // The is_mapped/reg register cache lives in the decl, so it is only usable
    // for RAM decls; a ROM decl (read-only flash) simply allocates a fresh reg.
    int rom = (XIDX(ix) < st->rom_nd);
    // A reference to a NAMED object is never cached. The cache keys on the decl,
    // which is the module TEMPLATE and is shared by every instance -- so caching
    // `safe.a` would hand its register to `other.a`. The rmap[] check used to
    // catch that, because an index carried its object number; it cannot now, and
    // widening rmap to xindex_t would cost RAM on every target to serve a case
    // that costs one extra LD to get right. See asm_seto.
    int named = (XOBJ(ix) != XOBJ_GLOBAL) && (XOBJ(ix) != XOBJ_CURRENT);

    if ((ap = st->cs->ap) != NULL) {
	// Check if already mapped AND mapping is still valid
	if (!rom && !named && decl(st,XIDX(ix),is_mapped)) {
	    reg_t r = decl(st,XIDX(ix),reg);
	    if (st->cs->ap->rmap[r] == XIDX(ix))
		return r;  // mapping still valid
	    // Stale mapping - clear it
	    csp_decl_set_is_mapped(ram_decl_at(st,XIDX(ix)), 0);
	}
	dst = alloc_reg(st);
	if (!rom && !named) {
	    csp_decl_set_is_mapped(ram_decl_at(st,XIDX(ix)), 1);
	    csp_decl_set_reg(ram_decl_at(st,XIDX(ix)), dst);
	    ap->rmap[dst] = XIDX(ix);
	}
	// A constant loads as an immediate; a #param does NOT. It is a
	// DECL_CONSTANT with `local` set, and its value can change while the
	// program runs, so it has to be LOADED from the slot setup_decl gave it
	// like any variable. Baking it in here would be the same bug as folding
	// it in push_var, one layer down.
	if ((decl(st,XIDX(ix),type) == DECL_CONSTANT) &&
	    !decl(st,XIDX(ix),local)) {
	    value_t val = decl(st, XIDX(ix), cn_init);
	    vtype_t vt = decl(st,XIDX(ix),vt);
	    if (!csp_load_value(st, dst, vt, val))
		return -1;
	    return dst;
	}
	// generate LD instruction for variables and params, track for <- rules
	if (!asm_mem(st,OP_LD,dst,ix))
	    return -1;
	return dst;
    }
    return 0;
}


// generate LD/LI.. load value into a register if not already
NOINLINE int csp_load(csp_rt_t* st, rentry_t* rp)
{
    if (!rp->L && st->cs->ap) { // not loaded and generate code
	int r;

	if (rp->X) {  // load variable
	    if (rp->part != PART_VAL) {  // config part: fresh LDP, never cached
		r = alloc_reg(st);
		if (!asm_mem_part(st, OP_LDP, r, rp->ix, rp->part))
		    return -1;
	    }
	    else if (rp->A) {
		// An array element must NOT go through map_reg. That cache keys
		// on the DECLARATION, and every element of an array shares one
		// -- so `A[j]` would be handed the register still holding
		// `A[i]`. Fresh register, arm the subscript, emit the LD.
		r = alloc_reg(st);
		arm_subscript(st, rp->areg, rp->ix);
		if (!asm_mem(st, OP_LD, r, rp->ix))
		    return -1;
		free_reg(st, rp->areg);   // the SETOX consumed it
	    }
	    else if ((r = map_reg(st, rp->ix)) < 0)
		return -1;
	}
	else if (rp->I) {
	    r = alloc_reg(st);
	    if (!csp_load_value(st, r, rp->vt, rp->val))
		return -1;
	}
	rp->reg = r;
	rp->L = 1;
    }
    return rp->reg;
}


// Push immediate value (integer, float, or string constant)
NOINLINE static int push_imm(csp_rt_t* st, rentry_t* rstack, int ep,
		    vtype_t vt, value_t val)
{
    rstack[ep] = (rentry_t){ .reg = 0, .val = val, .vt  = vt,
			     .L=0, .I=1, .X=0 };
    return ep+1;
}

// Push string constant. A literal is an IMMEDIATE whose value is a POSITION in
// the string table -- not a reference to a declaration. It used to mint a dummy
// DECL_CONSTANT to hang the position on; now the position is the value itself,
// which is what the rest of the machinery already assumed: csp_load_value does
// `asm_LI(x, val.s)` for V_STRING, i.e. it loads a position as an immediate.
//
// So the entry has to be flagged .I (immediate), not .X (ix is a decl index).
// Left as .X it failed pmatch_const_s's `if (!result.I)` test, so
// `#variable A string = "World"` quietly lost its initialiser -- and anything
// downstream that trusted .X would have read a string position as a decl index.
NOINLINE static int push_str(csp_rt_t* st, rentry_t* rstack, int ep,
		    char* ptr, int len)
{
    value_t v;
    int pos;

    if ((pos = lookup_string(st, ptr, len)) < 0) {
	if ((pos = new_string(st, ptr, len)) < 0)
	    return -1;
    }
    v.s = pos;
    return push_imm(st, rstack, ep, V_STRING, v);
}

// Push variable/declaration reference
NOINLINE static int push_var(csp_rt_t* st, rentry_t* rstack, int ep,
			     xindex_t ix, vtype_t vt)
{
    value_t val;
    int I = 0;

    // A #param is a DECL_CONSTANT with `local` set, and the ONE thing it must not
    // do is fold: its value can change while the program runs, so a rule has to
    // read the slot setup_decl gave it (constants have one anyway -- CT[Idx]
    // needs it). Everything else about it is a constant.
    if ((decl(st,INDEX(ix),type) == DECL_CONSTANT) &&
	!decl(st,INDEX(ix),local)) {
	I = 1;
	val = decl(st, INDEX(ix), cn_init);
    }
    else if ((decl(st,INDEX(ix),type) == DECL_VARIABLE) ||
	     (decl(st,INDEX(ix),type) == DECL_CONSTANT)) {
	add_var(st->cs, ix);
	if (st->cs->ev) {
	    ctx_save_t sv;
	    index_t rx = ctx_enter(st, ix, &sv);
	    I = 1;
	    val = csp_value(st, rx);
	    if (CSP_MASK(vt, TYPE_BITS) == V_FLOAT)   // a literal float is IEEE bits
		val.u = fv_to_ieee(val.f);
	    ctx_leave(st, &sv);
	}
    }
    else {
	val = rstack[ep].val;
    }
    rstack[ep] = (rentry_t) { .ix=ix, .val=val, .L=0, .I=I, .X=1, .vt = vt };
    return ep+1;
}

// Push L-value (assignment target, index only, no load)
NOINLINE static int push_lval(rentry_t* rstack, int ep, xindex_t ix, vtype_t vt)
{
    rstack[ep] = (rentry_t) { .ix=ix,.X=1,.L=0,.I=0,.vt=vt };
    return ep+1;
}

// Push a config-part L-value (<var> '.' <part> '='): defer to the store, don't
// fold to a read the way push_part does -- process_assign turns it into an STP
// (or a direct csp_dio_set_part in immediate mode).
NOINLINE static int push_lval_part(rentry_t* rstack, int ep, xindex_t ix,
				   csp_part_t part, vtype_t vt)
{
    rstack[ep] = (rentry_t) { .ix=ix,.X=1,.L=0,.I=0,.part=part,.vt=vt };
    return ep+1;
}

// Push a config-part read (<var> '.' <part>), e.g. Led.pin, Frame.endian.
// During eval fold it to the current part value; otherwise defer to an LDP.
NOINLINE static int push_part(csp_rt_t* st, rentry_t* rstack, int ep,
			      xindex_t ix, csp_part_t part)
{
    if (st->cs->ev) {
	ctx_save_t sv;
	value_t pv;
	index_t rx = ctx_enter(st, ix, &sv);
	csp_dio_get_part(st, rx, &pv, part, DIN);
	ctx_leave(st, &sv);
	return push_imm(st, rstack, ep, V_INTEGER, pv);
    }
    rstack[ep] = (rentry_t){ .ix=ix, .L=0, .I=0, .X=1, .part=part,
			     .vt=V_INTEGER };
    return ep+1;
}

// Push register result (from operation)
NOINLINE static int push_reg(rentry_t* rstack, int ep, reg_t r, vtype_t vt,
			     value_t val, int imm)
{
    rstack[ep] = (rentry_t){.val=val,.reg=r,.X=0,.I=imm,.L=1,.vt=vt };
    return ep+1;
}

// Convert operand to float (int→float via cvtif). An unsigned converts the
// same way: it shares the integer's representation, and every value a float
// (Q16.16 or not) can hold is below 2^31. Refused, `Vraw * 0.001465` with an
// unsigned #analog multiplied the raw counts as if they were already a float.
NOINLINE static bool_t coerce_to_float(csp_rt_t* st, rentry_t* e)
{
    rentry_t ent = *e;

    if (ent.vt == V_FLOAT) return 1;  // already float
    if ((ent.vt != V_INTEGER) && (ent.vt != V_UNSIGNED))
	return 0;                       // can only convert int

    // For variables (X=1), load first then convert
    if (ent.X && st->cs->ap) {
	if (csp_load(st, &ent) < 0)
	    return 0;
    }

    // A literal is converted here when the float is the same on every node
    // -- or when no image is being made -- and at run time when it is not.
    if (ent.I && !ent.X && (!st->cs->ap || st->cs->ev ||
			    ((ent.val.i >= -32768) && (ent.val.i <= 32767)))) {
	ent.val.u = fv_to_ieee(op_CVTIF(ent.val.i));
	ent.I = 1;
	ent.L = 0;
    }
    else if (st->cs->ap) {
	reg_t r;
	if (!ent.L && (csp_load(st, &ent) < 0))     // a literal, for run time
	    return 0;
	r = alloc_reg(st);
	if (!asm_CVTIF(st, r, ent.reg))
	    return 0;
	free_reg(st, ent.reg);
	ent.reg = r;
	ent.L = 1;
	ent.I = 0;
    }
    ent.vt = V_FLOAT;
    *e = ent;
    return 1;
}

// Convert operand to int (float→int via cvtfi)
NOINLINE static bool_t coerce_to_int(csp_rt_t* st, rentry_t* e)
{
    rentry_t ent = *e;

    if (ent.vt == V_INTEGER) return 1;  // already int
    if (ent.vt != V_FLOAT) return 0;  // can only convert float

    // For variables (X=1), load first then convert
    if (ent.X && st->cs->ap) {
	if (csp_load(st, &ent) < 0)
	    return 0;
    }

    // A literal's integer is taken here when every node takes the same --
    // the float is exact in both formats -- or when no image is being made.
    if (ent.I && !ent.X && (!st->cs->ap || st->cs->ev ||
			    fix_ieee_exact(ent.val.u))) {
	ent.val.i = op_CVTFI(fv_from_ieee(ent.val.u));
	ent.I = 1;
	ent.L = 0;
    }
    else if (st->cs->ap) {
	reg_t r;
	if (!ent.L && (csp_load(st, &ent) < 0))     // a literal, for run time
	    return 0;
	r = alloc_reg(st);
	if (!asm_CVTFI(st, r, ent.reg))
	    return 0;
	free_reg(st, ent.reg);
	ent.reg = r;
	ent.L = 1;
	ent.I = 0;
    }
    ent.vt = V_INTEGER;
    *e = ent;
    return 1;
}

// Coerce rhs value to the declared type of assignment target ix
NOINLINE static bool_t coerce_assign(csp_rt_t* st, xindex_t ix, rentry_t* e)
{
    vtype_t lt = decl(st,XIDX(ix),vt);

    // A #local BINDS a formula; assigning to it later is the one mistake this
    // construct invites, and "unknown variable" would be a lie -- the name is
    // perfectly well known. Every assignment target in the compiler passes
    // through here, which is why the check lives in this function and not in
    // the three places that build one.
    //
    // The exception is the declaration's OWN rule: csp_parse_local emits
    // `name = <formula>` and marks the target here for the length of that
    // parse (+1, so a zeroed struct means "none" -- decl index 0 is real).
    // A #param carries the same bit but the opposite exception: changing it from
    // OUTSIDE is the point, so an immediate (`> Kp = 7`, st->cs->ev) is allowed
    // and a rule is not. A rule that writes its own configuration is the bug
    // this catches.
    if (decl(st,XIDX(ix),local) &&
	(st->cs->local_def != (index_t)(XIDX(ix) + 1))) {
	int param = (decl(st,XIDX(ix),type) == DECL_CONSTANT);
	if (!(param && st->cs->ev)) {
	    if (csp_set_error(st, param ? ERR_ASSIGN_TO_PARAM
				        : ERR_ASSIGN_TO_LOCAL))
		csp_set_err_arg_int(st, 0, 0);
	    return 0;
	}
    }

    if (e->vt == V_UNSIGNED)  // same representation as int
	e->vt = V_INTEGER;
    if ((lt == V_FLOAT) && (e->vt == V_INTEGER))
	return coerce_to_float(st, e);
    if (((lt == V_INTEGER) || (lt == V_UNSIGNED)) && (e->vt == V_FLOAT))
	return coerce_to_int(st, e);
    return 1;
}

// Process binary assignment operator: generates ST instruction
// Returns new ep on success, -1 on error
NOINLINE static int process_assign(csp_rt_t* st, opcode_t op, rentry_t* rstack, int ep)
{
    rentry_t lhs = rstack[ep-2];
    rentry_t rhs = rstack[ep-1];

#ifdef DEBUG
    if (debug) {
    printf("ASSIGN ");
    print_rentry(st, "lhs", &lhs);
    print_rentry(st, "rhs", &rhs);
    printf("\n");
    }
#endif

    if (lhs.ix == BAD_INDEX) {
	// FIXME: error "left and side is not an lvalue"
	// can we print left hand side? maybe not worth it!
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }

    // Type conversion to declared target type if needed
    if (!coerce_assign(st, lhs.ix, &rhs))
	return -1;

    // Compiled path: collapse LI+ST into a single STI for a small immediate
    // plain-value store (mirror of EQI). Keeps e.g. State=OFF one instruction.
    if (st->cs->ap && (lhs.part == PART_VAL) && fits_sti(op, &rhs)) {
	// asm_STI reaches asm_seto too, so an array lvalue arms here as well --
	// `P[Idx] = 0` is exactly the shape this fast path exists for, and
	// skipping it would cost an instruction per store in array-heavy code.
	if (lhs.A) {
	    arm_subscript(st, lhs.areg, lhs.ix);
	}
	if (!asm_STI(st, 0, lhs.ix, (int8_t)rhs.val.i))
	    return -1;
	if (lhs.A)
	    free_reg(st, lhs.areg);
	rstack[ep-2] = rhs;   // result is the rhs (for chaining A=B=1)
	return ep - 1;
    }

    if (csp_load(st, &rhs) < 0)
	return -1;

    if (!rhs.L && st->cs->ap) {
	// is this an internal error?
	csp_set_error(st, ERR_SYNTAX);  // rhs must have value
	return -1;
    }

    if (!st->cs->ap) {
	// Immediate mode STORES, and a store needs leaf storage. This path is
	// also reached with codegen off while pmatch merely VALIDATES an
	// expression range -- before csp_rt_start has laid the view/heap tables
	// out, csp_view() then indexes a null table. `st->started` is exactly
	// "value ops are now valid" (see csp_rt_start), so an assignment that
	// arrives before it is refused instead of taking the machine down.
	if (!st->started) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	if (rhs.I) {
	    ctx_save_t sv;
	    index_t lx;
	    if (rhs.vt == V_FLOAT)                  // IEEE bits to the node's own
		rhs.val.f = fv_from_ieee(rhs.val.u);
	    lx = ctx_enter(st, lhs.ix, &sv);
	    if (lhs.part != PART_VAL) {  // <var> '.' <part> = imm  (config write)
		csp_dio_set_part(st, lx, rhs.val, lhs.part, DOUT);
		bitset_set(st->dset, st_index(st, lx)); // must commit
		st->es.anyd = CSP_TRUE;
	    }
	    else
		csp_set_value(st, lx, rhs.val);
	    ctx_leave(st, &sv);
	    // Only THIS branch records. The compiled path below emits a store for
	    // a rule to run, and a rule writing a config part is the program doing
	    // its job -- not someone configuring the unit. csp_settings_record
	    // ignores everything that is neither a config part nor a #param.
	    csp_settings_record(st, lhs.ix, lhs.part, rhs.val);
	}
    }
    else { // Generate store instruction
	if (lhs.part != PART_VAL) {  // <var> '.' <part> = rhs  -> STP
	    if (!asm_mem_part(st, OP_STP, rhs.reg, lhs.ix, lhs.part))
		return -1;
	}
	else {
	    // `A[i] = rhs`: arm the subscript so asm_seto lays the SETOX down
	    // in front of the store, exactly as the read path does.
	    if (lhs.A) {
		arm_subscript(st, lhs.areg, lhs.ix);
	    }
	    if (!asm_mem(st, op, rhs.reg, lhs.ix))
		return -1;
	    if (lhs.A)
		free_reg(st, lhs.areg);   // the SETOX consumed it
	}
    }
    // Result is the rhs (for chaining A=B=1)
    rstack[ep-2] = rhs;
    return ep - 1;
}

// An operation on an unsigned operand YIELDS unsigned -- otherwise the type is
// lost after one step and `(Pi+1) % 10` divides signed again. Comparisons are
// the exception: their result is a truth value, and calling it unsigned would
// make `(A < B) - 1` count the wrong way.
NOINLINE static vtype_t unsigned_rtype(opcode_t op, vtype_t rt)
{
    if (rt != V_INTEGER)
	return rt;
    switch(op) {
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_REM:
    case OP_SLA: case OP_SRA:
    case OP_BAND: case OP_BOR: case OP_BXOR:
    case OP_NEG: case OP_BNOT: case OP_MOV:
	return V_UNSIGNED;
    default:
	return rt;
    }
}

// `a > b` is `b < a`. Turn the one into the other, in place, and say whether it
// happened -- the caller then has to exchange the two operands to match.
//
// The whole reason `>` and `>=` are not opcodes: the runtime already computes
// the answer with the operands the other way round, so four encodings, four
// eval_op cases and four op_info rows bought nothing that swapping two register
// numbers does not. See csp_instr_alu_t.swap.
NOINLINE static int mirror_op(int* op)
{
    // An if-chain, not a switch: OP_GT and OP_GTE are #defines above the
    // opcode_t range (see csp.h), and -Wswitch objects to a case label that is
    // not a member of the enum being switched on.
    if (*op == OP_GT)  { *op = OP_LT;  return 1; }
    if (*op == OP_GTE) { *op = OP_LTE; return 1; }
    return 0;
}

// Get float version of arithmetic opcode (or same if no float version).
// No `>`/`>=` rows: mirror_op runs FIRST and has already turned them into
// OP_LT/OP_LTE, so the float form needed here is OP_FLT/OP_FLTE -- which is
// also why there is no float pseudo-opcode to invent.
NOINLINE static opcode_t float_op(opcode_t op)
{
    switch(op) {
    case OP_ADD: return OP_FADD;
    case OP_SUB: return OP_FSUB;
    case OP_MUL: return OP_FMUL;
    case OP_DIV: return OP_FDIV;
    case OP_NEG: return OP_FNEG;
    case OP_MOV: return OP_FMOV;
    case OP_LT:  return OP_FLT;
    case OP_LTE: return OP_FLTE;
    case OP_EQEQ: return OP_FEQEQ;
    case OP_NEQ: return OP_FNEQ;
    default: return op;
    }
}

NOINLINE value_t eval1(csp_rt_t* st, opcode_t op, value_t y)
{
    value_t sx, sy, x;
    int leave;
    csp_instr_t ci;

    // Built through the setters, not a designated initializer: the record is
    // laid out by utils/layout.terms now, and a union initializer would put
    // gcc's packer back in charge of what the ROM looks like.
    memset(&ci, 0, sizeof(ci));
    csp_instr_set_op(&ci, op);
    csp_instr_set_a_x(&ci, 0);
    csp_instr_set_a_y(&ci, 1);
    csp_instr_set_a_z(&ci, 2);
    
    sx = st->es.reg[0]; sy = st->es.reg[1];
    st->es.reg[1] = y;
    eval_op(st, 0, &ci, &leave);
    x = st->es.reg[0];
    st->es.reg[0] = sx; st->es.reg[1] = sy;
    return x;
}


// `uns` rides along for the same reason it rides on the instruction: the folder
// runs the REAL opcode through eval_op, so a folded `4294967287 % 10` has to
// take the same arm the emitted instruction would.
NOINLINE value_t eval2(csp_rt_t* st, opcode_t op, value_t y, value_t z, int uns)
{
    value_t sx, sy, sz, x;
    int leave;
    csp_instr_t ci;

    // Through the setters, as above: a designated initializer on the union puts
    // gcc's bit-field packer back in charge of the ROM format.
    memset(&ci, 0, sizeof(ci));
    csp_instr_set_op(&ci, op);
    csp_instr_set_a_x(&ci, 0);
    csp_instr_set_a_y(&ci, 1);
    csp_instr_set_a_z(&ci, 2);
    csp_instr_set_a_u(&ci, (uint8_t)(uns != 0));

    sx = st->es.reg[0]; sy = st->es.reg[1]; sz = st->es.reg[2];
    st->es.reg[1] = y; st->es.reg[2] = z;
    eval_op(st, 0, &ci, &leave);
    x = st->es.reg[0];
    st->es.reg[0] = sx; st->es.reg[1] = sy; st->es.reg[2] = sz;    
    return x;
}


// A float operation on two literals, folded only when the answer is the same
// on every node: both operands exact in Q16.16 and so is the result -- which
// then is exact in IEEE too, as IEEE rounds correctly. Worked in Q16.16, with
// integers: the compiler needs no float on any node. 0: leave it to run time.
NOINLINE static int fold_float(opcode_t op, uint32_t a, uint32_t b, value_t* r)
{
    int64_t qa, qb, q;
    uint32_t bits;

    if (!fix_ieee_exact(a) || !fix_ieee_exact(b))
	return 0;
    qa = fix_from_ieee(a);
    qb = fix_from_ieee(b);
    switch (op) {
    case OP_FADD: q = qa + qb; break;
    case OP_FSUB: q = qa - qb; break;
    case OP_FMUL:
	q = qa * qb;
	if (q & 0xFFFF)
	    return 0;
	q /= 65536;
	break;
    case OP_FDIV:
	if ((qb == 0) || ((qa * 65536) % qb))
	    return 0;
	q = (qa * 65536) / qb;
	break;
    case OP_FLT:   r->i = (qa < qb);  return 1;
    case OP_FLTE:  r->i = (qa <= qb); return 1;
    case OP_FEQEQ: r->i = (qa == qb); return 1;
    case OP_FNEQ:  r->i = (qa != qb); return 1;
    case OP_AND:   r->i = (qa && qb); return 1;
    case OP_OR:    r->i = (qa || qb); return 1;
    default: return 0;
    }
    if ((q < INT32_MIN) || (q > INT32_MAX))
	return 0;
    bits = fix_to_ieee((int32_t)q);
    if (!fix_ieee_exact(bits) || (fix_from_ieee(bits) != (int32_t)q))
	return 0;
    r->u = bits;
    return 1;
}

// Two literals folded: integers as the runtime computes them; floats (their
// IEEE bits) in the node's own arithmetic when no image is being made, else
// by fold_float.
NOINLINE static int fold2(csp_rt_t* st, opcode_t op, rentry_t* a, rentry_t* b,
			  int uns, vtype_t rt, value_t* r)
{
    value_t na, nb;
    if (a->vt != V_FLOAT) {
	*r = eval2(st, op, a->val, b->val, uns);
	return 1;
    }
    if (st->cs->ap && !st->cs->ev)
	return fold_float(op, a->val.u, b->val.u, r);
    na.f = fv_from_ieee(a->val.u);
    nb.f = fv_from_ieee(b->val.u);
    *r = eval2(st, op, na, nb, uns);
    if (rt == V_FLOAT)
	r->u = fv_to_ieee(r->f);
    return 1;
}

NOINLINE static int fold1(csp_rt_t* st, opcode_t op, rentry_t* a, vtype_t rt,
			  value_t* r)
{
    value_t na;
    if (a->vt != V_FLOAT) {
	*r = eval1(st, op, a->val);
	return 1;
    }
    if (st->cs->ap && !st->cs->ev) {
	switch (op) {
	case OP_FNEG: r->u = a->val.u ^ 0x80000000UL; return 1;
	case OP_FMOV: r->u = a->val.u; return 1;
	case OP_NOT:  r->i = ((a->val.u & 0x7FFFFFFFUL) == 0); return 1;
	default: return 0;
	}
    }
    na.f = fv_from_ieee(a->val.u);
    *r = eval1(st, op, na);
    if (rt == V_FLOAT)
	r->u = fv_to_ieee(r->f);
    return 1;
}

NOINLINE static int process_op(csp_rt_t* st, tok_t tok, rentry_t* rstack, int ep)
{
    int dst;
    opcode_t op;
    vtype_t rt;
    int uns = 0;                 // operands are unsigned (see csp_instr_alu_t.u)
    int swapped = 0;             // `>` was mirrored (see csp_instr_alu_t.swap)
    int iop;                     // op before the enum narrowing -- op_table_code
				 // may hand back OP_GT, which is not an opcode_t
    int arity = op_table_arity(tok);
    value_t result;

    // An operator with nothing under it. Reached whenever the constant folder is
    // handed a position that is not an expression at all -- a pattern probing an
    // alternative does exactly that, and a scan bounded by a stop-set hands over
    // one token when it finds the stop token immediately. `rstack[ep-2]` with
    // ep = 0 then reads BELOW the stack, which is a real read of the frame under
    // it, not a wrong answer.
    if (ep < arity)
	return PARSE_ERROR;

    switch(arity) {
    case 2: {
	rentry_t* a = &rstack[ep-2];
	rentry_t* b = &rstack[ep-1];

	switch(tok) {
	case RIMP:
	    st->cs->rimp = 0;
	    if ((ep = process_assign(st, OP_STIMP, rstack, ep)) < 0)
		return PARSE_ERROR;
	    break;
	case EQ:
	    if ((ep = process_assign(st, OP_ST, rstack, ep)) < 0)
		return PARSE_ERROR;
	    break;
	case COMMA:
	    // comma: side effects already done via ST, just keep right operand
	    if (a->L) free_reg(st, a->reg);
	    *a = *b;
	    ep--;
	    break;
	default: {
	    vtype_t at = a->vt;
	    vtype_t bt = b->vt;

	    // Type coerce: promote to float if either operand is float
	    // Mirror `>`/`>=` FIRST, before the float form is chosen and before
	    // anything looks at the operands: everything downstream -- float_op,
	    // the constant folder, the register loads, csp_opcode_rtype, the emit
	    // -- then sees a plain LT/LTE and needs no special case. Folding
	    // especially: eval2 would otherwise be handed an opcode the runtime
	    // has no arm for, and `3 > 5` would fold to whatever the default arm
	    // left behind.
	    //
	    // The CONTENTS are exchanged, not the pointers: the result has to land
	    // back in *a, which is rstack[ep-2], and the caller's ep-- depends on
	    // that. Exchanging registers is also why this reorders nothing that
	    // matters -- both operands are already evaluated by the time we are
	    // here, so no side effect moves.
	    iop = op_table_code(tok);
	    swapped = mirror_op(&iop);
	    if (swapped) {
		rentry_t t = *a; *a = *b; *b = t;
	    }
	    if (at == V_FLOAT || bt == V_FLOAT) {
		if (((at == V_INTEGER) || (at == V_UNSIGNED)) &&
		    !coerce_to_float(st, a))
		    return PARSE_ERROR;
		if (((bt == V_INTEGER) || (bt == V_UNSIGNED)) &&
		    !coerce_to_float(st, b))
		    return PARSE_ERROR;
		op = float_op((opcode_t)iop);
	    } else {
		op = (opcode_t)iop;
		// C's rule: one unsigned operand makes the whole operation
		// unsigned. `Pi % 10` has a plain INT literal on the right and
		// still has to divide unsigned.
		uns = ((at == V_UNSIGNED) || (bt == V_UNSIGNED));
	    }
	    rt = csp_opcode_rtype(op);
	    if (uns)
		rt = unsigned_rtype(op, rt);
#ifdef DEBUG
	    if (debug) {
	    printf("op=%s\n", csp_opcode_name(op));
	    print_rentry(st, "L", a);
	    print_rentry(st, "R", b);
	    printf("\n");
	    }
#endif
	    if ((!st->cs->ap || ( !a->X && !b->X ))
		&& a->I && b->I && (csp_opcode_arity(op) == 2) &&
		fold2(st, op, a, b, uns, rt, &result)) {
		// constant fold
		if (a->L) free_reg(st, a->reg);
		if (b->L && (a->reg != b->reg)) free_reg(st, b->reg);
		a->X = a->L = 0;
		a->I = 1;
		a->val = result;
		// The folded value has the OPERATION's type, not the left
		// operand's -- `1.5 < 2.0` folds to a truth value, and an
		// unsigned fold has to keep saying unsigned.
		a->vt = rt;
	    }
	    else {
		if (csp_load(st, a) < 0) return -1;
		if (csp_load(st, b) < 0) return -1;
		if (a->L && b->L) {
		    dst = alloc_reg(st);
		    if (st->cs->ap != NULL) {
			if (!asm_bop(st, op, dst, a->reg, b->reg, uns, swapped))
			    return PARSE_ERROR;
			free_reg(st, a->reg);
			if (a->reg != b->reg)
			    free_reg(st, b->reg);
		    }
		    a->reg = dst;
		    a->I = 0;
		    a->vt = rt;
		}
		else if (st->cs->ap)
		    return -1;
		else {
		    a->I = a->L = a->X = 0;
		    a->vt = rt;
		}
	    }
	    ep--;
	}
	}
	break;
    }
    case 1: {
	rentry_t* a = &rstack[ep-1];
	vtype_t at = a->vt;

	// Select float op if operand is float
	if (at == V_FLOAT) {
	    op = float_op(op_table_code(tok));
	} else {
	    op = op_table_code(tok);
	    uns = (at == V_UNSIGNED);
	}
	rt = csp_opcode_rtype(op);
	if (uns)
	    rt = unsigned_rtype(op, rt);   // ~X and -X on unsigned stay so

#ifdef DEBUG
	if (debug) {
	printf("op=%s\n", csp_opcode_name(op));
	print_rentry(st, "A", a);
	printf("\n");
	}
#endif
	if (!a->X && a->I && (csp_opcode_arity(op) == 1) &&
	    fold1(st, op, a, rt, &result)) { // constant fold
	    if (a->L) free_reg(st, a->reg);
	    a->val = result;
	    a->X = a->L = 0;
	    a->I = 1;
	}
	else {
	    if (csp_load(st, a) < 0) return -1;
	    if (a->L) { // generate code
		dst = alloc_reg(st);
		if (st->cs->ap != NULL) {
		    if (!asm_uop(st, op, dst, a->reg))
			return PARSE_ERROR;
		    free_reg(st, a->reg);
		}
		a->reg = dst;
		a->I = 0;
		a->vt = rt;
	    }
	    else if (st->cs->ap)
		return -1;
	    else
		a->I = a->L = a->X = 0;
	}
	a->vt = rt;
	break;
    }
    case 0:
	return PARSE_ERROR;
    }
    return ep;
}

// function flags (FUNC_PURE | FUNC_RONAME)
uint8_t func_flags(const csp_func_t* fn, int i, int rom)
{
    return rd8(&fn[i].flags, rom);
}

#define func_pure(fn,i,rom)   (func_flags((fn),(i),(rom)) & FUNC_PURE)
#define func_roname(fn,i,rom) (func_flags((fn),(i),(rom)) & FUNC_RONAME)

uint8_t fn_type(const csp_func_t* fn, int j, int rom)
{
    uint16_t argtypes = rd16(&fn->argtypes, rom);
    return (argtypes >> 4*j) & 0xf;
}

static uint8_t func_namelen(const csp_func_t* fn,int i, int rom)
{
    return rd8(&fn[i].namelen, rom);
}

uint8_t func_rtype(const csp_func_t* fn, int i, int rom)
{
    return rd8(&fn[i].rtype, rom);
}

// What a call actually returns. A fixed rtype answers for itself; V_NUMBER
// means "the same kind the arguments were", so a single float argument makes
// the whole call float and everything else stays integer. argcode holds the
// ORIGINAL argument types, 4 bits each -- V_NUMBER parameters are not coerced
// on the way in, which is exactly what makes this readable here.
vtype_t call_rtype(uint8_t rtype, uint16_t argcode, int arity)
{
    int j;
    if (rtype != V_NUMBER)
	return (vtype_t) rtype;
    for (j = 0; j < arity; j++) {
	if (((argcode >> 4*j) & 0xf) == V_FLOAT)
	    return V_FLOAT;
    }
    return V_INTEGER;
}

// match function template this code assumes type coerce int->flt
// flt->int. the goal is to match BEST? function to use
// return 0 on match
// return argument number 1...n on mismatch
int csp_match_args(csp_rt_t* st, const csp_func_t* fn, int arity, rentry_t* rarg,
		   int rom)
{
    int j;
    for (j = 0; j < arity; j++) {
	rentry_t arg = rarg[j];
	vtype_t argvt = arg.vt;
	uint8_t ftype = fn_type(fn, j, rom);
	switch(ftype) {
	case V_ANY:
	    break;
	case V_NUMBER:
	    if (argvt == V_INTEGER) break;
	    if (argvt == V_FLOAT) break;
	    goto mismatch;
	case V_INTEGER:
	    if (argvt == V_INTEGER) break;
	    if (argvt == V_FLOAT) break;    // coerce!
	    goto mismatch;
	case V_FLOAT:
	    if (argvt == V_FLOAT) break;
	    if (argvt == V_INTEGER) break;  // coerce!
	    goto mismatch;
	case V_STRING:
	    if (argvt == V_STRING) break;
	    goto mismatch;
	case V_INDEX:
	    if (arg.X) break;
	    goto mismatch;
	case V_TIMER:
	    if (arg.X && (decl(st,INDEX(arg.ix),type) == DECL_TIMER)) break;
	    goto mismatch;
	case V_DIGITAL:
	    if (arg.X && (decl(st,INDEX(arg.ix),type) == DECL_DIGITAL)) break;
	    goto mismatch;
	case V_ANALOG:
	    if (arg.X && (decl(st,INDEX(arg.ix),type) == DECL_ANALOG)) break;
	    goto mismatch;
	case V_FIELD:
	    if (arg.X && (decl(st,INDEX(arg.ix),type) == DECL_FIELD)) break;
	    goto mismatch;
	case V_EDGE:
	    if (arg.X && ((decl(st,INDEX(arg.ix),type) == DECL_DIGITAL) ||
			  ((decl(st,INDEX(arg.ix),type) == DECL_VARIABLE) &&
			   !decl(st,INDEX(arg.ix),local))))
		break;
	    goto mismatch;
	default:
	    goto mismatch;
	}
    }
    return 0;
mismatch:
    return j+1;
}

static const char* func_name(const csp_func_t* fn, int i, int rom)
{
    return (const char*) rdvp(&fn[i].name, rom);
}


static int csp_match_fn(csp_rt_t* st,
			const csp_func_t* fn, int num, int rom,
			const tstr_t* name,
			uint8_t arity, rentry_t* rarg)
{
    int i;
    int a, f = -1;
    for (i = 0; i < num; i++) {
	if ((func_arity(fn,i,rom) == arity) &&
	    (func_namelen(fn,i,rom) == name->len)) {
	    const char* fnm = func_name(fn, i, rom);
	    int eq = func_roname(fn,i,rom)
		? (ro_memcmp(name->ptr, fnm, name->len) == 0)   // name in ROM
		: (memcmp(name->ptr, fnm, name->len) == 0);     // name in RAM
	    if (eq) {
		int j;
		if ((j=csp_match_args(st, &fn[i], arity, rarg, rom)) == 0) // ok
		    return i;
		f = i;  // last name match
		a = j;  // and argument poistion that failed
	    }
	}
    }
    if (f >= 0) {
	if (csp_set_error(st, ERR_FUNCTION_ARGUMENT_TYPE_MISMATCH)) {
	    csp_set_err_arg_tstr(st, 0, name);
	    csp_set_err_arg_int(st, 1, arity);
	    csp_set_err_arg_int(st, 2, a);
	}
    }
    return -1;
}

const csp_func_t* csp_match_func(csp_rt_t* st,
				 const tstr_t* name,
				 uint8_t arity, rentry_t* rarg,
				 int* is_user, int* func_idx)
{
    int idx;

    if (st->ufuncs) {
	if ((idx = csp_match_fn(st, st->ufuncs, st->num_ufuncs, st->ufuncs_rom,
				name, arity, rarg)) >= 0) {
	    *is_user = 1;
	    *func_idx = idx;
	    return &st->ufuncs[idx];
	}
    }
    if ((idx = csp_match_fn(st, csp_builtin_funcs,
			    ro_byte(&csp_num_builtin_funcs), BUILTIN_ROM,
			    name, arity, rarg)) >= 0) {
	*is_user = 0;
	*func_idx = idx;
	return &csp_builtin_funcs[idx];
    }
    if (csp_set_error(st, ERR_FUNCTION_DOES_NOT_EXIST)) {
	csp_set_err_arg_tstr(st, 0, name);
	csp_set_err_arg_int(st, 1, arity);
    }
    return NULL;
}

//       rstack
//  0    arg0   ep-(4-0)
//  1    arg1   ep-(4-1)
//  2    arg2   ep-(4-2)
//  3    arg3   ep-(4-3)
//  ep
//
NOINLINE static int process_fcall(csp_rt_t* st, const token_t* word,
				  uint8_t arity, rentry_t* rstack, int ep)
{
    int dst, n, j;
    const csp_func_t* func = NULL;
    uint16_t argcode = 0;
    uint8_t argimm = 0;
    unsigned call_obj = XOBJ_GLOBAL;    // object an index argument named, if any
    // int func_res;
    int is_user;
    int numflt = 0;                     // any V_NUMBER argument is float
    int func_idx;
    int from;                           // func table in ROM?
    rentry_t* rarg = &rstack[ep-arity]; // first arg
    value_t dval = {.u = 0};   // result value when folded; 0 keeps it defined
    int imm = 0;

    // timeout(T) is an INSTRUCTION, not a call. The generic path below costs
    // three -- an OP_LI to materialise the timer's index, an OP_ARG to move it
    // into an argument register, and the OP_CALL -- and the callee then reads a
    // single bit out of the timer's slot. OP_TMO carries the index in the
    // instruction word and does it in one.
    //
    // Intercepted HERE, before the argument loop: past this point the OP_ARG
    // has already been emitted and there is nothing left to save.
    //
    // By NAME, and BEFORE csp_match_func: the builtin table no longer has a
    // `timeout` row at all, so the lookup would fail with "function does not
    // exist" before anything got the chance to special-case it. Matching on the
    // characters is also what keeps this from going stale -- removing the row
    // shifted every function index after it.
    //
    // A user function may not shadow it: the name resolves to the instruction
    // whatever csp_set_ufuncs was handed, which is the same rule every other
    // built-in operator follows.
    if ((arity == 1) &&
	(word->v.str.len == 7) &&
	(ro_memcmp(word->v.str.ptr, s_timeout, 7) == 0)) {
	rentry_t arg = rarg[0];
	if (arg.vt != V_TIMER) {
	    j = 0;
	    goto type_mismatch;
	}
	ep -= arity;
	if (!st->cs->ap) {
	    // Immediate `> timeout(T)`: no instruction stream to run it in, so
	    // ask the runtime directly -- the same answer OP_TMO would give.
	    value_t v;
	    v.i = st->started ? csp_timer_fired(st, XIDX(arg.ix)) : 0;
	    return push_imm(st, rstack, ep, V_INTEGER, v);
	}
	dst = alloc_reg(st);
	// asm_mem lays down the OP_SETO when the timer names an object, which
	// is the same binding the call path did through call_obj.
	if (!asm_mem(st, OP_TMO, dst, arg.ix))
	    return -1;
	return push_reg(rstack, ep, dst, V_INTEGER, dval, 0);
    }

    if ((func = csp_match_func(st, &word->v.str, arity,
			       rarg, &is_user, &func_idx)) == NULL)
	return -1;
    from = is_user ? st->ufuncs_rom : BUILTIN_ROM;

    n = arity;
    // A V_NUMBER parameter is NOT coerced -- the argument keeps its own
    // representation and avt tells the callee which it got. With more than one
    // such parameter they must still agree, or fn_min would compare a plain
    // integer against a fixpoint word. So settle the common type first: one
    // float argument makes every V_NUMBER position float.
    for (j = 0; j < n; j++) {
	if ((fn_type(func, j, from) == V_NUMBER) && (rarg[j].vt == V_FLOAT)) {
	    numflt = 1;
	    break;
	}
    }
    for (j = 0; j < n; j++) {
	rentry_t arg = rarg[j];
	vtype_t argvt = arg.vt;
	vtype_t argtype = fn_type(func, j, from); // read RO data!

	if ((argtype == V_NUMBER) && numflt)
	    argvt = V_FLOAT;              // what the callee will actually see

	argcode |= (argvt << 4*j);
	argimm  |= (arg.I << j);

	// check arguments & coerce
	switch(argtype) {
	case V_ANY:
	    break;  // OK
	case V_NUMBER:
	    if (!((arg.vt == V_INTEGER) || (arg.vt == V_FLOAT)))
		goto type_mismatch;
	    if (numflt && (arg.vt == V_INTEGER) && !coerce_to_float(st, &arg))
		goto type_mismatch;
	    break;
	case V_INTEGER:
	    if (!coerce_to_int(st, &arg))
		goto type_mismatch;
	    break;
	case V_FLOAT:
	    if (!coerce_to_float(st, &arg))
		goto type_mismatch;
	    break;
	case V_STRING:
	    if (argvt != V_STRING)
		goto type_mismatch;
	    break;
	case V_TIMER:
	case V_DIGITAL:
	case V_ANALOG:
	case V_FIELD:
	case V_EDGE:
	case V_INDEX:
	    // check object type !!!
	    if (!arg.X) { // must be a "variable"
		goto type_mismatch;
	    }
	    arg.X = 0;
	    arg.I = 1;
	    // An index passed BY VALUE -- timeout(T), changed(X) -- has to be a
	    // narrow ENCODED index: the callee resolves it with st_index. So it
	    // is narrowed here, and if it names an object the OP_SETO goes in
	    // front of the CALL instead of in front of a memory instruction. The
	    // callee then resolves CURRENT-relative inside that object, and
	    // eval_op's tail puts the context back afterwards.
	    {
		unsigned m = XOBJ(arg.ix);
		if ((m != XOBJ_GLOBAL) && (m != XOBJ_CURRENT)) {
		    // One OP_SETO can only point at one object, and it is
		    // consumed by the single instruction after it.
		    if ((call_obj != XOBJ_GLOBAL) && (call_obj != m)) {
			csp_set_error(st, ERR_SYNTAX);
			return -1;
		    }
		    call_obj = m;
		}
		arg.val.u = MAKE_INDEX(m ? CURRENT : GLOBAL, XIDX(arg.ix));
	    }
	    break;
	default:
	    if (argtype != argvt)
		goto type_mismatch;
	    break;
	}
	// Hand the COERCED value back to the stack entry: the constant fold
	// below reads rarg[j].val, so without this an int promoted to float
	// would be folded as a raw integer bit pattern.
	rarg[j].val = arg.val;
	if (csp_load(st, &arg) < 0) {
	    csp_set_error(st, ERR_INTERNAL_ERROR);
	    return -1;
	}
	if (!asm_ARG(st, arg.reg, j)) {
	    csp_set_error(st, ERR_INTERNAL_ERROR);
	    return -1;
	}
	if (arg.L) free_reg(st, arg.reg);
    }
    // check if we can evaluate a pure function
    // note that we may have generated arguments anyway, may be
    // optimise to remove extra instructions in the future
    // we may have to do a "dryrun" to check if function is pure
    // or we have special functions
    // Fold when all args are immediate AND either the function is pure, or we
    // are in eval mode (st->cs->ev, i.e. an immediate `> expr` at the prompt) where
    // even an impure call like latch()/print() must run now for its side effect
    // -- otherwise the emitted OP_CALL is never executed and the call no-ops.
    //
    // And the result is an immediate ONLY when it was folded. It used to be
    // whenever every argument was -- which a call with none always is -- so
    // tick() and cycle() came back as immediate 0, and `tick() > 1000` folded
    // to a constant false (csp_cc's compile_check found it, 2026-11-17).
    imm = (argimm == ((1 << arity)-1)) &&
	(func_pure(func,0,from) || st->cs->ev);
    // A float argument is IEEE bits here. Making an image, a call folds only
    // on floats exact in both formats: then every node gets the same answer.
    for (j = 0; imm && (j < arity) && st->cs->ap && !st->cs->ev; j++)
	if ((((argcode >> 4*j) & 0xf) == V_FLOAT) && !fix_ieee_exact(rarg[j].val.u))
	    imm = 0;
    if (imm) {
	value_t arg[MAX_ARGS];
	csp_func_fn fn = NULL;

	if (is_user)
	    fn = func_fn(st->ufuncs, func_idx, st->ufuncs_rom);
	else
	    fn = func_fn(csp_builtin_funcs, func_idx, BUILTIN_ROM);
	for (j = 0; j < arity; j++) {
	    arg[j] = rarg[j].val;
	    if (((argcode >> 4*j) & 0xf) == V_FLOAT)
		arg[j].f = fv_from_ieee(arg[j].u);
	}
	dval = fn(st, argcode, arg, arity);
	if (call_rtype(func_rtype(func, 0, from), argcode, arity) == V_FLOAT)
	    dval.u = fv_to_ieee(dval.f);
    }

    // pop rstack
    if (n > 0) {
	ep -= n;
    }
    dst = alloc_reg(st);
    // An index argument named an object: bind it for the CALL itself.
    if (call_obj != XOBJ_GLOBAL) {
	csp_instr_t* sp = alloc_instr_ptr(st, NULL, OP_SETO);
	if (sp == NULL)
	    return -1;
	csp_instr_set_o_obj(sp, call_obj);
    }
    if (!asm_CALL(st, dst, func_idx, is_user, argcode))
	return -1;
    return push_reg(rstack, ep, dst,
		    call_rtype(func_rtype(func, 0, from), argcode, arity),
		    dval, imm);

type_mismatch:
    if (csp_set_error(st, ERR_FUNCTION_ARGUMENT_TYPE_MISMATCH)) {
	csp_set_err_arg_tstr(st, 0, &word->v.str);
	csp_set_err_arg_int(st, 1, arity);
	csp_set_err_arg_int(st, 2, j);
    }
    return -1;
}

// More pending than the parser's stacks hold. Returns 0, the parse's error.
NOINLINE static int expr_too_deep(csp_rt_t* st)
{
    if (csp_set_error(st, ERR_EXPR_DEPTH))
	csp_set_err_arg_int(st, 0, MAX_PARSE_STACK_DEPTH);
    return 0;
}

void print_stack_used()
{
    // stack debug
    csp_print_lit("StackUsed=");
    csp_print_int(stack_used());
    csp_println();
}

// num_toks is number of tokens on input, consumed on output
// result receives the expression result (reg, immediate flag, value, type)
// returns: 1=ok, 0=error
NOINLINE index_t make_buf_view(csp_rt_t* st, xindex_t parent,
			       ivalue_t b0, ivalue_t b1);

// Is the token a buffer byte position known when the program is built: a
// number, or a name that folds to one -- a #define or a #constant? 1 and the
// position, or 0, with no error set. A #param is not: it can change after the
// build. One token and no arithmetic, on purpose: this runs inside
// csp_parse_expr, and a nested csp_parse_expr would double the deepest stack
// path on AVR. Anything else is a RUNTIME subscript, `Frame[BytePos]`.
NOINLINE static int buf_const_tok(csp_rt_t* st, const token_t* t,
				  ivalue_t* pos)
{
    index_t ix;
    vtype_t dvt;
    value_t dval;

    if (t->t == INT) {
	*pos = t->v.val.i;
	return 1;
    }
    if (t->t != WORD)
	return 0;
    ix = csp_lookup_decl(st, &t->v.str);
    if ((ix != BAD_INDEX) &&
	(decl(st, INDEX(ix), type) == DECL_CONSTANT) &&
	!decl(st, INDEX(ix), local)) {
	*pos = decl(st, INDEX(ix), cn_init).i;
	return 1;
    }
    if ((ix == BAD_INDEX) && def_lookup(st, &t->v.str, &dvt, &dval) &&
	((dvt == V_INTEGER) || (dvt == V_UNSIGNED))) {
	*pos = dval.i;
	return 1;
    }
    return 0;
}

// One END of a byte range, `Buf[a..b]`, at tv[i]. A range's width has to be
// known when it is built, so both ends must be constants. Returns the index of
// the token after it, -1 with the error set.
NOINLINE static int buf_subscript(csp_rt_t* st, const token_t* tv, int i,
				  int n, ivalue_t* pos)
{
    if ((i < n) && buf_const_tok(st, &tv[i], pos))
	return i + 1;
    if ((i < n) && (tv[i].t == WORD)) {
	if (csp_set_error(st, ERR_INDEX_NOT_CONST))
	    csp_set_err_arg_tstr(st, 0, &tv[i].v.str);
    }
    else
	csp_set_error(st, ERR_SYNTAX);
    return -1;
}

NOINLINE int csp_parse_expr(csp_rt_t* st, const token_t* tv, size_t* num_toks,
		   rentry_t* result)
{
    tok_t tok;
    tokval_t tval;
    tok_t ptok = NONE;   // previous operator/token
    int pp = 0;         // operator stack pointer
    int ep = 0;         // expression stack pointer
    uint32_t ostack[MAX_PARSE_STACK_DEPTH];  // stack of operators
    rentry_t rstack[MAX_PARSE_STACK_DEPTH];  // stack of {reg, index}
    xindex_t ix;   // may name an object until asm_* narrows it
    int i = 0;
    size_t n = *num_toks;
    int in_func = 0;

    csp_stack_mark();   // deepest known point (the expression parser + pmatch
			// recursion); this is where margin bottoms out

next:
    if ((i >= n) || (tv[i].t==NEWLINE) || (tv[i].t==NONE))  // end-of-list
	goto out;
    if (ep >= MAX_PARSE_STACK_DEPTH)    // a token pushes one operand at most
	return expr_too_deep(st);
    tok  = tv[i].t;
    tval = tv[i].v;
    i++;
    switch(tok) {
    case QUEST: i--; goto out;
    case PLUS:
	if ((ptok == NONE) || (ptok == RP) ||
	    ((ptok != INT) && (ptok != WORD) && (ptok != FLT)))
	    tok = PLUS1;
	goto operator;
    case MINUS:
	if ((ptok == NONE) || (ptok == RP) ||
	    ((ptok != INT) && (ptok != WORD) && (ptok != FLT)))
	    tok = MINUS1;
	goto operator;
    case LP:
	if (pp >= MAX_PARSE_STACK_DEPTH)
	    return expr_too_deep(st);
	ostack[pp++] = LP; ptok = LP; break;
    case RB: {
	// Close an array subscript: reduce the index expression, take the
	// register it landed in, and push the ELEMENT as the primary the whole
	// `A[...]` was. The register stays allocated -- it is read by the SETOX
	// that asm_seto lays down when the access is finally emitted, which may
	// be a long way from here (`A[i] = B[j] + 1` has two live at once).
	uint32_t marker;
	xindex_t aix;
	int ep0;
	uint16_t alen;
	vtype_t avt;
	reg_t r;

	while (pp && !IS_MARKER(ostack[pp-1]) && (ostack[pp-1] != LP)) {
	    if ((ep = process_op(st, ostack[pp-1], rstack, ep)) < 0)
		return 0;
	    pp--;
	}
	if (!pp || !IS_ARR_MARKER(ostack[pp-1])) {
	    csp_set_error(st, ERR_SYNTAX);      // `]` with no `A[` open
	    return 0;
	}
	marker = ostack[--pp];
	ep0 = ARR_MARKER_EP(marker);
	if (IS_OBJ_MARKER(marker))
	    aix = MAKE_XINDEX(ostack[--pp], ARR_MARKER_IX(marker));
	else
	    aix = MAKE_XINDEX(ARR_MARKER_CUR(marker) ? XOBJ_CURRENT : XOBJ_GLOBAL,
			      ARR_MARKER_IX(marker));
	// Exactly one value between the brackets: `A[]` leaves none, `A[i,j]`
	// leaves two. Both are the user's mistake, not something to guess at.
	if (ep != ep0 + 1) {
	    csp_set_error(st, ERR_SYNTAX);
	    return 0;
	}
	alen = subscript_len(st, XIDX(aix));
	avt  = decl(st,XIDX(aix),vt);

	// A CONSTANT subscript needs no instruction at all: fold it into the
	// element's own declaration index. `A[2]` then costs exactly what `A`
	// costs, its bounds check happens HERE instead of every cycle, and
	// immediate mode (`> A[1] = 5` at the prompt, where there is no
	// instruction stream to put a SETOX in) works by the same path.
	if (rstack[ep-1].I && !rstack[ep-1].L) {
	    ivalue_t k = rstack[ep-1].val.i;
	    if ((k < 0) || (k >= (ivalue_t)alen)) {
		csp_set_error(st, ERR_INDEX_RANGE);
		return 0;
	    }
	    ep--;
	    // A buffer byte (`Frame[2*N]`, an expression that still folds) is
	    // a view of its own at that byte, not the declaration k past it.
	    if (decl(st, XIDX(aix), type) == DECL_VIEW) {
		index_t bx = decl(st, XIDX(aix), ca_id);
		ivalue_t b0 = decl(st, XIDX(aix), ca_bit) + k*8;
		if ((aix = make_buf_view(st, MAKE_XINDEX(XOBJ(aix), bx),
					 b0, b0 + 7)) == BAD_INDEX)
		    return 0;
	    }
	    else
		aix = MAKE_XINDEX(XOBJ(aix), XIDX(aix) + (index_t)k);
	    if ((i < n) && ((tv[i].t == EQ) || (tv[i].t == RIMP)))
		ep = push_lval(rstack, ep, aix, avt);
	    else if ((ep = push_var(st, rstack, ep, aix, avt)) < 0)
		return 0;
	    ptok = WORD;
	    goto after_primary;
	}
	// A named object's element at a runtime index: see where `[' opened.
	{
	    unsigned mo = XOBJ(aix);
	    if ((mo != XOBJ_GLOBAL) && (mo != XOBJ_CURRENT)) {
		csp_set_error(st, ERR_SYNTAX);
		return 0;
	    }
	}
	// A runtime subscript becomes a SETOX in front of the access. With
	// codegen OFF nothing is emitted here either: pmatch validates an
	// expression range with cs.ap NULL before asm_rule compiles it for real,
	// so this runs twice and only the second pass lays instructions down.
	// Erroring on the first pass rejected every runtime subscript there is.
	if (st->cs->ap != NULL) {
	    if (csp_load(st, &rstack[ep-1]) < 0)
		return 0;
	    r = rstack[ep-1].reg;
	}
	else
	    r = 0;
	ep--;                                   // subscript leaves the stack
	// The entry is built here rather than through push_var, which FOLDS a
	// DECL_CONSTANT to its init value. That is right for a scalar -- `A = B`
	// and `A = 5` are the same code -- and wrong for `CT[Idx]`, where the
	// element is not known until the program runs: folding would bake
	// element 0 into every reference. A deferred access is emitted instead,
	// and the constant's own storage (setup_decl allocates it) is read.
	rstack[ep] = (rentry_t) { .ix = aix, .vt = avt,
				  .L = 0, .I = 0, .X = 1,
				  .A = 1, .areg = r };
	ep++;
	ptok = WORD;
	goto after_primary;
    }
    case RP:
	if (pp == 0)
	    return 0;
	// Process operators until we hit LP or a function marker
	// Check if we're inside a function call

	for (int k = pp-1; k >= 0; k--) {
	    // Stop at the nearest marker of EITHER kind: an array subscript
	    // between here and the call means the comma is not this call's.
	    if (IS_MARKER(ostack[k])) {
		in_func = IS_FUNC_MARKER(ostack[k]);
		break;
	    }
	    if (ostack[k] == LP) break;
	}
	while(pp && ((tok = ostack[pp-1]) != LP) && !IS_MARKER(tok)) {
	    // COMMA inside function call: just pop it, don't combine args
	    if (tok == COMMA && in_func) {
		pp--;
		continue;
	    }
	    if ((ep = process_op(st, tok, rstack, ep)) < 0)
		return 0;
	    pp--;
	}
	if (pp && IS_FUNC_MARKER(ostack[pp-1])) {
	    uint32_t marker = ostack[--pp];
	    int j = FUNC_MARKER_TIX(marker);
	    int ep0 = FUNC_MARKER_EP(marker);
	    uint8_t arity = ep - ep0;

	    if ((ep = process_fcall(st, &tv[j], arity, rstack, ep)) < 0) {
		csp_set_error(st, ERR_SYNTAX);
		return 0;
	    }
	}
	else if (pp && (ostack[pp-1] == LP)) {
	    pp--;  // pop the LP for regular parentheses
	}
	else {
	    return 0;  // mismatched )
	}
	tok = RP;
	ptok = INT;
	// A closed group is an operand like any other: a primary right after it
	// starts the NEXT thing. It went on reading instead, so on an object
	// line `A=(X >> 1) B=2` was one expression, failed, and every binding
	// was lost -- examples/adder3.csp's a1 and a2 had no A and no B.
	goto after_primary;
    case INT:
	if ((ep = push_imm(st, rstack, ep, V_INTEGER, tval.val)) < 0)
	    return 0;
	ptok = INT;
	goto after_primary;
    case FLT:
	if ((ep = push_imm(st, rstack, ep, V_FLOAT, tval.val)) < 0)
	    return 0;
	ptok = FLT;
	goto after_primary;
    case STR:
	if ((ep = push_str(st, rstack, ep, tval.str.ptr, tval.str.len)) < 0)
	    return 0;
	ptok = STR;
	goto after_primary;
    case T_IN:  case T_OUT:  case T_INOUT: // dir keyword as int  (Led.dir=out)
    case T_NATIVE: case T_LITTLE: case T_BIG: {  // endian keyword as int
	value_t kv;
	kv.i = (tok==T_IN)    ? DIR_IN  : (tok==T_OUT)    ? DIR_OUT   :
	       (tok==T_INOUT) ? DIR_INOUT :
	       (tok==T_NATIVE) ? E_NATIVE : (tok==T_LITTLE) ? E_LITTLE : E_BIG;
	if ((ep = push_imm(st, rstack, ep, V_INTEGER, kv)) < 0)
	    return 0;
	ptok = INT;
	goto after_primary;
    }
    case WORD: {
	if (tv[i].t == LP) {
	    // It's a function call - push marker to ostack and skip LP
	    ostack[pp] = MAKE_FUNC_MARKER(i-1, ep);
	    pp++;
	    i++;  // skip the LP token
	    ptok = LP;
	}
	else {
	    vtype_t vt;
	    ivalue_t p0;         // a constant buffer byte position
	    // Not a function - regular variable/decl/state lookup.
	    //
	    // A state name resolves through csp_lookup_decl too now: states are
	    // DECL_STATES declarations and share the one namespace. So the type
	    // decides what it IS, rather than a fallback deciding it after the
	    // first lookup came up empty -- which is what makes `x = red` and
	    // `State = red` mean the same thing about `red`.
	    //
	    // Falling through here as if a block were a variable is not merely
	    // wrong, it CORRUPTS: map_reg caches a register by writing is_mapped
	    // and reg through DECL_COMMON, and those bits are the low six of
	    // name3. `State = c` used to overwrite the third state's name.
	    ix = csp_lookup_decl(st,&tval.str);
	    // A #local carries no name in its declaration -- it lives in the
	    // define buffer until #end -- so csp_lookup_decl cannot find one.
	    // Looked up here, before the state and #define paths, because within
	    // its own module a local is an ordinary leaf and everything below
	    // (module context, subscripts, parts) applies to it unchanged.
	    if (ix == BAD_INDEX) {
		index_t lx = def_lookup_local(st, &tval.str);
		if (lx != BAD_INDEX)
		    ix = MAKE_INDEX(0, lx);
	    }
	    if ((ix == BAD_INDEX) ||
		(decl(st,XIDX(ix),type) == DECL_STATES)) {
		int s = lookup_state(st, &tval.str);
		if (s >= 0) {
		    value_t sv;
		    sv.i = s;   // lookup_state returns the number
		    if ((ep = push_imm(st, rstack, ep, V_INTEGER, sv)) < 0)
			return 0;
		    ptok = INT;
		    goto after_primary;
		}
		// A #define: a compile-time name with no declaration behind it.
		// Looked up AFTER declarations and states so a real leaf always
		// wins -- a define cannot shadow something that exists.
		{
		    vtype_t dvt;
		    value_t dval;
		    if (def_lookup(st, &tval.str, &dvt, &dval)) {
			if ((ep = push_imm(st, rstack, ep, dvt, dval)) < 0)
			    return 0;
			ptok = INT;
			goto after_primary;
		    }
		}
		if (csp_set_error(st, ERR_VARIABLE_NOT_DECLARED)) {
		    csp_set_err_arg_tstr(st, 0, &tval.str);
		}
		return 0;
	    }
	    // Handle obj.field access
	    if ((decl(st,INDEX(ix),type) == DECL_OBJECT) &&
		(tv[i].t == DOT) && (tv[i+1].t == WORD)) {
		index_t mx = decl(st, INDEX(ix), mq_mx);  // module def
		ivalue_t dn = decl(st, INDEX(mx), md_n);  // number of elements
		index_t jx;
		tval = tv[i+1].v;
		if ((jx = lookup_decl_in(st, &tval.str,
					 INDEX(mx)+1,INDEX(mx)+1+dn)) == BAD_INDEX) {
		    if (csp_set_error(st, ERR_FIELD_NOT_FOUND)) {
			csp_set_err_arg_tstr(st, 0, &tval.str);
		    }
		    return 0;
		}
		// A #local is NOT a member. It is a formula the module evaluates
		// for itself, it settles within one cycle, and nothing outside
		// has any business reading it -- `obj.temp` would look like a
		// value that lives somewhere when it is really a step in a
		// calculation. Its own error, because "field not found" would be
		// a lie: the name is right there.
		// ...except a `#local ... out', which exists to be read.
		if (decl(st, INDEX(jx), local) &&
		    (decl(st, INDEX(jx), type) == DECL_VARIABLE) &&
		    (decl(st, INDEX(jx), dir) != DIR_OUT)) {
		    if (csp_set_error(st, ERR_LOCAL_SCOPE))
			csp_set_err_arg_tstr(st, 0, &tval.str);
		    return 0;
		}
		// A NAMED object. asm_mem_part/asm_memi turn this into an OP_SETO
		// in front of the access; until then the object rides in the high
		// half of the xindex.
		ix = MAKE_XINDEX(decl(st, INDEX(ix), mq_m), XIDX(jx));
		i += 2;
	    }
	    // Apply module context
	    if ((XOBJ(ix) == XOBJ_GLOBAL) && is_module_local(st, ix))
		ix = MAKE_XINDEX(XOBJ_CURRENT, XIDX(ix));

	    // Buf[pos] / Buf[pos0..pos1] -- byte access on a buffer
	    //
	    // A position that is not one constant token -- a #param, a
	    // variable, arithmetic -- is a RUNTIME subscript, `Frame[BytePos]`:
	    // the access is the byte at position 0 and an OP_SETOX in bits mode
	    // moves it when the program runs. It opens like an array subscript
	    // and the RB below closes it the same way.
	    if ((i+2 < n) && (tv[i].t == LB) &&
		(decl(st,INDEX(ix),type) == DECL_BUFFER) &&
		(tv[i+2].t != DOTDOT) &&      // a range: both ends constant
		!(buf_const_tok(st, &tv[i+1], &p0) && (tv[i+2].t == RB))) {
		unsigned mo = XOBJ(ix);
		index_t vx;
		if (((mo != XOBJ_GLOBAL) && (mo != XOBJ_CURRENT)) ||
		    (pp >= MAX_PARSE_STACK_DEPTH)) {
		    csp_set_error(st, ERR_SYNTAX);
		    return 0;
		}
		if ((vx = make_buf_view(st, ix, 0, 7)) == BAD_INDEX)
		    return 0;
		ostack[pp++] = MAKE_ARR_MARKER(mo == XOBJ_CURRENT,
					       INDEX(vx), ep);
		i++;              // skip '['
		ptok = LP;        // a subscript opens like a paren
		goto next;
	    }
	    if ((i < n) && (tv[i].t == LB) &&
		(decl(st,INDEX(ix),type) == DECL_BUFFER)) {
		ivalue_t p1;
		i++;                                   // '['
		if ((i = buf_subscript(st, tv, i, (int)n, &p0)) < 0)
		    return 0;
		p1 = p0;
		if (tv[i].t == DOTDOT) {
		    if ((i = buf_subscript(st, tv, i+1, (int)n, &p1)) < 0)
			return 0;
		}
		if (tv[i].t != RB) { csp_set_error(st, ERR_SYNTAX); return 0; }
		i++;                                   // ']'
		if ((ix = make_buf_view(st, ix, p0*8, (p1+1)*8-1)) == BAD_INDEX)
		    return 0;
	    }

	    // <var> '.' <part>  -- config part read (obj.field handled above)
	    if ((i+1 < n) && (tv[i].t == DOT) &&
		(decl(st,INDEX(ix),type) != DECL_OBJECT)) {
		csp_part_t pt = part_from_token(&tv[i+1]);
		if (pt != PART_LAST) {
		    i += 2;
		    // '=' / '<-' after the part -> assignment target (STP), else
		    // a plain part read (LDP / eval-fold).
		    if ((i < n) && ((tv[i].t == EQ) || (tv[i].t == RIMP))) {
			ep = push_lval_part(rstack, ep, ix, pt,
					    decl(st,INDEX(ix),vt));
		    }
		    else if ((ep = push_part(st, rstack, ep, ix, pt)) < 0)
			return 0;
		    ptok = WORD;
		    goto after_primary;
		}
	    }

	    // A[expr] -- array element with a runtime index. The subscript is an
	    // ordinary expression, so it is parsed by THIS loop: push a marker
	    // that acts like LP (nothing reduces past it) and let RB close it.
	    // No recursion into csp_parse_expr -- csp_stack_mark sits in this
	    // function because it is where the margin bottoms out on AVR, and a
	    // nested call would double the deepest path.
	    if ((i < n) && (tv[i].t == LB) &&
		is_subscriptable(decl(st,INDEX(ix),type))) {
		unsigned mo = XOBJ(ix);
		// A named object's array, `safe.A[k]`: the object goes under
		// the marker, and `]` takes it back. Only a constant k gets
		// through there -- a runtime one would need OP_SETO and OP_SETOX
		// at the same time, both one-shots consumed by the same access.
		if ((mo != XOBJ_GLOBAL) && (mo != XOBJ_CURRENT)) {
		    if (pp + 1 >= MAX_PARSE_STACK_DEPTH) {
			csp_set_error(st, ERR_SYNTAX);
			return 0;
		    }
		    ostack[pp++] = mo;
		    ostack[pp++] = MAKE_OBJ_MARKER(XIDX(ix), ep);
		    i++;
		    ptok = LP;
		    goto next;
		}
		if (pp >= MAX_PARSE_STACK_DEPTH) {
		    csp_set_error(st, ERR_SYNTAX);
		    return 0;
		}
		ostack[pp++] = MAKE_ARR_MARKER(mo == XOBJ_CURRENT,
					       XIDX(ix), ep);
		i++;              // skip '['
		ptok = LP;        // a subscript opens like a paren
		goto next;
	    }

	    // Check if this is an l-value (assignment target)
	    vt = decl(st,INDEX(ix),vt);
	    if ((i < n) && ((tv[i].t == EQ)||(tv[i].t == RIMP))) {
		// L-value: push index only, no load
		ep = push_lval(rstack, ep, ix, vt);
	    }
	    else {
		if ((ep = push_var(st, rstack, ep, ix, vt)) < 0)
		    return 0;
	    }
	    ptok = WORD;
	    goto after_primary;
	}
	break;
    }
    default:
	if (op_table_arity(tok) > 0)
	    goto operator;
	i--;      // return failed token
	goto out; // let tok terminate exprssion
	// return 0;
    }
    goto next;

after_primary:
    // After parsing a primary (INT, FLT, STR, WORD), check if next token
    // can continue the expression. If next is another primary, terminate.
    if (i < n) {
	switch (tv[i].t) {
	case INT: case FLT: case STR: case WORD:
	    goto out;  // next primary terminates expression
	default:
	    break;
	}
    }
    goto next;
operator:
    {
	int p1;
	if ((p1 = op_table_prec(tok)) == -1)
	    return 0;
	if (pp == 0) {      // MAX_PARSE_STACK_DEPTH > 0: room for one
	    if (tok == RIMP) { st->cs->rimp = 1; }
	    ostack[pp++] = tok;
	}
	else {
	    tok_t tok2 = ostack[pp-1];
	    int p2;
	    // Either marker acts like LP - don't process operators past it
	    if (IS_MARKER(tok2) || tok2 == LP) {
		if (pp >= MAX_PARSE_STACK_DEPTH)
		    return expr_too_deep(st);
		if (tok == RIMP) { st->cs->rimp = 1;  }
		ostack[pp++] = tok;
		ptok = tok;
		goto next;
	    }
	    p2 = op_table_prec(tok2);

	    while ( ((p2 > p1) && (tok2 != LP)) ||
		    ((p2 == p1) && (op_table_assoc(tok2) < 0))) {
		if ((ep = process_op(st, tok2, rstack, ep)) < 0)
		    return 0;
		pp--;
		if (pp == 0) break;
		tok2 = ostack[pp-1];
		if (IS_MARKER(tok2) || (tok2 == LP)) break;
		p2 = op_table_prec(tok2);
	    }
	    if (pp >= MAX_PARSE_STACK_DEPTH)
		return expr_too_deep(st);
	    if (tok == RIMP) { st->cs->rimp = 1; }
	    ostack[pp++] = tok;
	}
	ptok = tok;
    }
    goto next;
out: // expression is terminated with non-expression char
    while(pp > 0) {
	tok = ostack[--pp];
	if (tok == LP)
	    return 0;
	if ((ep = process_op(st, tok, rstack, ep)) < 0)
	    return 0;
    }
    if (pp < 0)
	return 0;
    if (ep == 1) {
	// printf("PARSE_EXPR tokens=%d\n", i);
	*num_toks = i;
	if (result)
	    *result = rstack[0];
	return 1;
    }
    return 0;
}

// parse expr while turn of codegen is the same as partial eval
NOINLINE int csp_parse_const_expr(csp_rt_t* st,
				  const token_t* tv, size_t* num_toks,
				  rentry_t* result)
{
    reg_allocator_t* saved_ap = st->cs->ap;
    int r;
    st->cs->ap = NULL;  // no codegen
    r = csp_parse_expr(st, tv, num_toks, result);
    st->cs->ap = saved_ap;
    return r;
}




// ':' <size> for anything that is a scalar (#variable, #constant, #analog,
// #field). The width has to fit DECL_COMMON.res, which is 5 bits holding
// bits-1: `#variable X:40` used to wrap to 8 and give a silently wrong field.
// (#buffer does NOT come here -- its size is bytes and lives in bf.nbytes.)
NOINLINE static int check_res(csp_rt_t* st, ivalue_t res)
{
    if ((res < 1) || (res > MAX_RES_BITS)) {
	csp_set_error(st, ERR_NUMBER_RANGE);
	return -1;
    }
    return 0;
}

// The value type a leaf gets when the declaration does not name one.
//
// A ONE-BIT SIGNED integer holds exactly 0 and -1, and nobody has ever meant
// that. `#variable Flag:1 = 1` stored -1, so `Flag == 1` was false and the flag
// was quietly dead -- the whole debounce chain in the dl1200 port sat still for
// this reason, because `Enable == EnPrev` compared 1 against -1. There is no
// reading of `:1` that wants a sign bit and no value bits.
//
// Two bits and up keep the signed default: {-2,-1,0,1} is a real range, and
// changing those would silently alter arithmetic in existing programs.
// `#variable X:1 integer` still gets what it asked for.
// --- #define ----------------------------------------------------------------
//
//   #define NAME VALUE          (no '=', like C's)
//
// A compile-time name. The value folds into the code exactly as a #constant's
// does; the difference is that NAME is forgotten when the program is built --
// it makes no declaration, never reaches ram_str, and never lands in a ROM
// image. See CSP_DEFINE_BYTES in csp.h for why it needs its own buffer.
//
// Entries are LEN NAME VT VALUE, bump-allocated. A redefinition APPENDS and the
// lookup walks backwards, so the newest wins -- cheaper than searching for the
// old one, and it matches how a second `#define` of the same name reads.

#if CSP_DEFINE_BYTES > 0

#define DEF_OVERHEAD (1 + 1 + (int)sizeof(value_t))   /* len + vt + value */

// Walk BACKWARDS from the newest entry. Returns 1 and fills vt/val on a hit.
NOINLINE static int def_lookup(csp_rt_t* st, const tstr_t* name,
			       vtype_t* vtp, value_t* valp)
{
    uint16_t p = 0;
    int found = 0;

    while (p + DEF_OVERHEAD <= st->def_used) {
	uint8_t len = (uint8_t)st->def_str[p];
	uint16_t next = (uint16_t)(p + 1 + len + 1 + sizeof(value_t));

	if (next > st->def_used)
	    break;
	if ((len == name->len) &&
	    (memcmp(&st->def_str[p+1], name->ptr, len) == 0)) {
	    *vtp = (vtype_t)(uint8_t)st->def_str[p + 1 + len];
	    memcpy(valp, &st->def_str[p + 1 + len + 1], sizeof(value_t));
	    found = 1;                  // keep going: the LAST one wins
	}
	p = next;
    }
    return found;
}

// --- #local names live here too -------------------------------------------
//
// A local's name is needed only while its module is being parsed: nothing
// outside may read it (ERR_LOCAL_SCOPE), the listings generate $N, and /state
// skips it. So it does not belong in ram_str, where it would spend part of the
// 512-byte ceiling that NAMEID_BITS puts on ROM and RAM names together.
//
// It rides in the same buffer as #define, tagged V_INDEX -- "this entry holds a
// declaration index, not a value" -- and the whole buffer is rolled back to
// where the block started when #end closes it: a module's, or an #in's or
// #when's (blk_pop). Bump in, bump out: the name and the scope end at the same
// place, which is the point.
// Whether local names can be held outside ram_str at all.
NOINLINE int def_add_local_probe(csp_rt_t* st) { (void)st; return 1; }

NOINLINE int def_add_local(csp_rt_t* st, const tstr_t* name, index_t di)
{
    value_t v;
    uint16_t need;
    uint8_t len;

    if (name->len > 255) {
	csp_set_error(st, ERR_NAME_TOO_LONG);
	return -1;
    }
    len = (uint8_t)name->len;
    need = (uint16_t)(1 + len + 1 + sizeof(value_t));
    if ((uint32_t)st->def_used + need > (uint32_t)CSP_DEFINE_BYTES) {
	if (csp_set_error(st, ERR_TOO_MANY_DEFINES))
	    csp_set_err_arg_int(st, 0, CSP_DEFINE_BYTES);
	return -1;
    }
    v.u = (uvalue_t)di;
    st->def_str[st->def_used] = (char)len;
    memcpy(&st->def_str[st->def_used + 1], name->ptr, len);
    st->def_str[st->def_used + 1 + len] = (char)V_INDEX;
    memcpy(&st->def_str[st->def_used + 1 + len + 1], &v, sizeof(value_t));
    st->def_used = (uint16_t)(st->def_used + need);
    return 0;
}

// The declaration a #local name stands for, or BAD_INDEX.
NOINLINE index_t def_lookup_local(csp_rt_t* st, const tstr_t* name)
{
    vtype_t vt;
    value_t val;

    if (!def_lookup(st, name, &vt, &val))
	return BAD_INDEX;
    if (vt != V_INDEX)
	return BAD_INDEX;               // a #define, not a #local
    return (index_t)val.u;
}

NOINLINE int csp_parse_define(csp_rt_t* st, token_t* tv, int ti, size_t n)
{
    rentry_t result;
    size_t num;
    uint16_t need;
    tstr_t name;
    uint8_t len;

    if ((ti + 1 >= (int)n) || (tv[ti].t != WORD)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    name = tv[ti].v.str;
    if (name.len > 255) {
	csp_set_error(st, ERR_NAME_TOO_LONG);
	return -1;
    }
    len = (uint8_t)name.len;

    // The value is a CONSTANT EXPRESSION, so `#define MASK HI|LO` works and a
    // define may be built from defines above it -- csp_parse_const_expr comes
    // back through the same primary lookup that resolves them.
    //
    // The NEWLINE is not part of the expression. Handing it in makes the parse
    // fail, and the pmatch-driven declarations never hit this because their
    // stop sets end the expression for them.
    {
	int end = (int)n;
	while ((end > ti + 1) && (tv[end-1].t == NEWLINE))
	    end--;
	num = (size_t)(end - (ti + 1));
    }
    if (num == 0) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    if (!csp_parse_const_expr(st, &tv[ti+1], &num, &result) || !result.I) {
	if (csp_set_error(st, ERR_SYNTAX))
	    csp_set_err_arg_tstr(st, 0, &name);
	return -1;
    }

    need = (uint16_t)(1 + len + 1 + sizeof(value_t));
    if ((uint32_t)st->def_used + need > (uint32_t)CSP_DEFINE_BYTES) {
	// Its own message: "string space exhausted" would point at ram_str,
	// which is exactly the buffer a #define does not use.
	if (csp_set_error(st, ERR_TOO_MANY_DEFINES))
	    csp_set_err_arg_int(st, 0, CSP_DEFINE_BYTES);
	return -1;
    }
    st->def_str[st->def_used] = (char)len;
    memcpy(&st->def_str[st->def_used + 1], name.ptr, len);
    st->def_str[st->def_used + 1 + len] = (char)result.vt;
    memcpy(&st->def_str[st->def_used + 1 + len + 1], &result.val,
	   sizeof(value_t));
    st->def_used = (uint16_t)(st->def_used + need);
    return 0;
}

#else  /* CSP_DEFINE_BYTES == 0 */

NOINLINE static int def_lookup(csp_rt_t* st, const tstr_t* name,
			       vtype_t* vtp, value_t* valp)
{
    (void)st; (void)name; (void)vtp; (void)valp;
    return 0;
}

// Its OWN error, not ERR_SYNTAX. A build with no define buffer still parses the
// keyword, and reporting "syntax error" sends the reader to look at a line that
// is written perfectly well. Say what is actually true: this build cannot.
NOINLINE int csp_parse_define(csp_rt_t* st, token_t* tv, int ti, size_t n)
{
    (void)tv; (void)ti; (void)n;
    csp_set_error(st, ERR_NO_DEFINES);
    return -1;
}

// With no buffer there is nowhere to put a local's name either, so it keeps the
// one in ram_str -- csp_parse_local falls back when this refuses.
NOINLINE int def_add_local_probe(csp_rt_t* st) { (void)st; return 0; }

NOINLINE int def_add_local(csp_rt_t* st, const tstr_t* name, index_t di)
{
    (void)st; (void)name; (void)di;
    return -1;
}

NOINLINE index_t def_lookup_local(csp_rt_t* st, const tstr_t* name)
{
    (void)st; (void)name;
    return BAD_INDEX;
}

#endif /* CSP_DEFINE_BYTES */

// A leaf that names no type. A declared WIDTH says it is that many bits --
// `#variable N:3` is 0..7, the way varp and a register read it -- so it is
// unsigned; with none at all it is a plain signed 32 bit integer. (Until
// 2026-11 every width but :1 was signed, and `Pos:3` counting to 4 wrapped
// to -4 with nothing to say so.) An explicit `integer`/`unsigned` still wins.
NOINLINE static vtype_t default_vt(int sized)
{
    return sized ? V_UNSIGNED : V_INTEGER;
}

// '#' 'module' <name>
NOINLINE int csp_parse_module(csp_rt_t* st, const token_t* tv,
			      const csp_stmt_t* sm)
{
    struct { tstr_t name; } d;
    index_t ix;
    int jx;
    int i;

    d.name = tv[SM_A(sm, 1)].v.str;
    // Mark before anything is emitted: this is where an aborted module rewinds to.
    csp_pstate_save(st, &st->cs->mod_mark);
    if ((ix = csp_new_udecl(st,&d.name,DECL_MODULE)) == BAD_INDEX)
	return -1;
    st->cs->save_sx = st->cs->sx;
    // A module gets its own State so that a state named inside it belongs to it
    // and numbers from its own base. A DATA-ONLY module -- a namespace, no
    // #states and no #in -- never reads it, and pays a whole leaf for it (22
    // bytes of RAM per instance after the view rework, and one more declaration
    // in every image).
    //
    // cs.no_state suppresses it. cs.sx is then left pointing at the ENCLOSING
    // State, which is the right fallback: a module with no states of its own has
    // nothing else it could mean. Only the built-in namespace sets this today --
    // deciding it automatically means knowing, at `#module`, whether the body
    // that has not been read yet uses states.
    if (!st->cs->no_state) {
	RO_TSTR(State, ros_State);
	index_t sx;
	sx = csp_new_decl(st,&State,DECL_VARIABLE,1);
	st->cs->sx = MAKE_XINDEX(XOBJ_CURRENT, XIDX(sx));
    }

    st->cs->mdef = ix;  // current module being defined
    if (!asm_ENTER(st, &jx, 0, ix))
	return -1;
    // ON THE SAME STACK as #in and #when. A module IS a block that `#end`
    // closes, and leaving it off meant `#when X` then `#module M` then `#end`
    // shut the #when -- the module stayed open and swallowed the rest of the
    // file. The mark is the OP_ENTER, not a gate; blk_pop reads `kind` before
    // touching it.
    if (!blk_push(st, (index_t)jx, BLK_MODULE, st->ps.line)) {
	csp_set_error(st, ERR_END_MISMATCH);
	return -1;
    }
    st->cs->ent = jx;   // entry point of module being defined
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_md_n(dp_, 0);
	    csp_decl_set_md_ent(dp_, st->cs->ent);
    }
    return 0;
}


// A BLOCK LEFT OPEN AT THE END OF A FILE.
//
// Silence was the old answer: everything after the missing `#end` was swallowed
// into the block, the file parsed, and the program ran with rules that fire only
// when a condition holds that the author thought applied to two lines.
//
// The INNERMOST is reported, and by the line it OPENED on -- where the file ends
// is where you notice, but the opening is where the mistake is.
NOINLINE int csp_check_blocks_closed(csp_rt_t* st)
{
    const csp_block_t* b;
    rostring_t what;

    if ((st->cs == NULL) || (st->cs->blk_depth == 0))
	return 0;
    b = &st->cs->blk[st->cs->blk_depth - 1];
    what = (b->kind == BLK_MODULE) ? ros_module
	 : (b->kind == BLK_WHEN)   ? ros_when
	 : (b->kind == BLK_ELSE)   ? ros_else
				   : ros_in;
    if (csp_set_error(st, ERR_BLOCK_OPEN)) {
	csp_set_err_arg_rostr(st, 0, what);
	csp_set_err_arg_int(st, 1, (int)b->line);
    }
    return -1;
}

// '#' 'end' [....]
NOINLINE int csp_parse_end(csp_rt_t* st)
{
    index_t mx, ex;
    int lx;

    // THE INNERMOST BLOCK, whichever kind it is. One stack, so `#end` cannot
    // close the wrong group -- with a flag per kind, `#when X / #in Idle / ... /
    // #end` shut the #when and left the #in open, and every line after it was
    // swallowed into a block that never ended.
    if (st->cs->blk_depth > 0) {
	if (st->cs->blk[st->cs->blk_depth - 1].kind != BLK_MODULE) {
	    blk_pop(st);
	    return 0;
	}
	// A module: the work below closes it, and the pop restores the state
	// context the module was opened in.
    }
    if ((mx = st->cs->mdef) == BAD_INDEX) {
	csp_set_error(st, ERR_END_MISMATCH);
	return -1;  // no module
    }
    if ((ex = csp_new_decl(st, NULL, DECL_END,0)) == BAD_INDEX)
	return -1;
    csp_decl_set_md_n(ram_decl_at(st, INDEX(mx)), (INDEX(ex) - INDEX(mx)) - 1);
    if (!asm_LEAVE(st, &lx, 0, 0))
	return -1;
    // ent MUST be OP_ENTER!
    //
    // e_num is a narrow field. Too long a body WRAPPED in it, and the ENTER
    // then skipped to somewhere inside the module: no error, and an `#in INIT'
    // that never ran. Written, read back, and refused if it did not survive.
    csp_instr_set_e_num(ram_instr_at(st, st->cs->ent), (lx - st->cs->ent - 1));
    if (instr(st, st->cs->ent, e_num) != (unsigned)(lx - st->cs->ent - 1)) {
	csp_instr_t probe;
	memset(&probe, 0, sizeof(probe));
	csp_instr_set_e_num(&probe, 0xffff);
	if (csp_set_error(st, ERR_MODULE_TOO_LONG)) {
	    csp_set_err_arg_int(st, 0, lx - st->cs->ent - 1);
	    csp_set_err_arg_int(st, 1, csp_instr_get_e_num(&probe));
	}
	return -1;
    }
    csp_instr_set_v_num(ram_instr_at(st, lx), instr(st, st->cs->ent, e_num));
    csp_instr_set_v_mx(ram_instr_at(st, lx), instr(st, st->cs->ent, e_mx));
    // stack?
    st->cs->mdef = BAD_INDEX;
    st->cs->ent = 0;
    st->cs->sx   = st->cs->save_sx;
    blk_pop(st);                // and the module's #local names with it
    return 0;
}

// ---------------------------------------------- the statement csp.y parsed
// csp_stmt_t: the statement's symbols as token intervals. These read the
// parts the declarations share; the grammar has already checked the shape.

// a constant integer, tv[a] .. tv[b-1]
NOINLINE static int stmt_int(csp_rt_t* st, const token_t* tv, int a, int b,
			     ivalue_t* ip)
{
    value_t v;

    if (csp_const_val(st, tv, a, b, V_INTEGER, &v) < 0) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    *ip = v.i;
    return 0;
}

// `[n]': the length, 1 without it. The upper bound is the SETOX len field,
// not a taste limit -- an array longer than it can express would be
// emitted with a wrapped bounds check, i.e. an unchecked one.
NOINLINE static int stmt_array(csp_rt_t* st, const token_t* tv,
			       const csp_stmt_t* sm, int k, ivalue_t* alen)
{
    if (SM_EMPTY(sm, k))
	return 0;
    *alen = tv[SM_A(sm, k) + 1].v.val.i;
    if ((*alen < 1) || (*alen > 0xffff) ||
	(st->ps.nd + *alen > MAX_DECLS)) {
	csp_set_error(st, ERR_NUMBER_RANGE);
	return -1;
    }
    return 0;
}

// `: <bits>', *res as it was without it
NOINLINE static int stmt_res(csp_rt_t* st, const token_t* tv,
			     const csp_stmt_t* sm, int k, ivalue_t* res)
{
    if (SM_EMPTY(sm, k))
	return 0;
    return stmt_int(st, tv, SM_A(sm, k) + 1, SM_B(sm, k), res);
}

// the options, on top of *opts. `bind <buffer>[<bits>]' is one of them to
// the grammar; where the declaration takes one, *bind is its token (the
// `bind'), -1 if there is none.
NOINLINE static int stmt_opts_bind(csp_rt_t* st, const token_t* tv,
				   const csp_stmt_t* sm, int k,
				   decl_opts_t* opts, int* bind)
{
    int i = SM_A(sm, k);
    int b = SM_B(sm, k);

    for (;;) {
	*opts = parse_opts(st, tv, &i, b, *opts);
	if (i == b)
	    return 0;
	// a bind: `bind' Name '[' ... ']'
	if (!bind || (*bind >= 0)) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	*bind = i;
	while (tv[i].t != RB)
	    i++;
	i++;
    }
}

NOINLINE static int stmt_opts(csp_rt_t* st, const token_t* tv,
			      const csp_stmt_t* sm, int k, decl_opts_t* opts)
{
    return stmt_opts_bind(st, tv, sm, k, opts, NULL);
}

// The parts of a declaration that all of #variable, #local, #param and
// #constant have: name, width, options, in this order of symbols. The type
// is the default for the width (default_vt) unless an option names one.
typedef struct {
    tstr_t name;
    ivalue_t res;
    decl_opts_t opts;
    ivalue_t alen;
    int bind;
} stmt_decl_t;

NOINLINE static int stmt_decl(csp_rt_t* st, const token_t* tv,
			      const csp_stmt_t* sm, int ka, int kr, int ko,
			      stmt_decl_t* d)
{
    d->name = tv[SM_A(sm, 1)].v.str;
    d->res = 8*sizeof(ivalue_t);
    d->opts.bits = 0;
    d->opts.vt = default_vt(!SM_EMPTY(sm, kr));
    d->alen = 1;
    d->bind = -1;
    if ((ka >= 0) && (stmt_array(st, tv, sm, ka, &d->alen) < 0))
	return -1;
    if ((stmt_res(st, tv, sm, kr, &d->res) < 0) ||
	(stmt_opts_bind(st, tv, sm, ko, &d->opts, &d->bind) < 0))
	return -1;
    return check_res(st, d->res);
}

// Assignment k of the statement as a rule body part. The target, if there
// is one, is read off its tokens: `obj[.fld[.pfld]]' and then `[i]',
// `[i..j]' (constants) or `[<expr>]'. asm_rule finds a plain target again
// where it stands before the operator.
NOINLINE static int stmt_part(csp_rt_t* st, const token_t* tv,
			      const csp_stmt_t* sm, int k, rule_body_part_t* p)
{
    int a = IV_A(sm->part[k].iv);
    int b = IV_B(sm->part[k].iv);
    int op = sm->part[k].op;
    int j = a;

    memset(p, 0, sizeof(*p));
    if (op == STMT_NO_OP) {
	p->rhs.pos = a;
	p->rhs.len = b - a;
	return 0;
    }
    p->assign = tv[op].t;           // EQ or RIMP
    p->rhs.pos = op + 1;
    p->rhs.len = b - (op + 1);
    p->obj = tv[j++].v.str;
    if ((j < op) && (tv[j].t == DOT)) {
	p->fld = tv[j + 1].v.str;
	j += 2;
	if ((j < op) && (tv[j].t == DOT)) {
	    p->pfld = tv[j + 1].v.str;
	    j += 2;
	}
    }
    if ((j < op) && (tv[j].t == LB)) {
	int i0 = j + 1, i1 = op - 1;  // inside the brackets
	int i, dd = -1, depth = 0;
	value_t v;

	for (i = i0; i < i1; i++) {
	    if ((tv[i].t == LP) || (tv[i].t == LB)) depth++;
	    else if ((tv[i].t == RP) || (tv[i].t == RB)) depth--;
	    else if ((tv[i].t == DOTDOT) && (depth == 0)) dd = i;
	}
	p->has_idx = LB;
	if (dd >= 0) {                  // a range: both ends constants
	    p->has_range = DOTDOT;
	    if ((stmt_int(st, tv, i0, dd, &p->idx0) < 0) ||
		(stmt_int(st, tv, dd + 1, i1, &p->idx1) < 0))
		return -1;
	}
	else if (csp_const_val(st, tv, i0, i1, V_INTEGER, &v) == 0)
	    p->idx0 = v.i;
	else {                          // an index known at run time
	    p->idxe.pos = i0;
	    p->idxe.len = i1 - i0;
	}
    }
    return 0;
}

// An expression read through once before it is compiled, as the patterns
// read every one they captured: it checks the names, and a string in it is
// made here, in front of what the rule compiles to.
NOINLINE static int stmt_expr(csp_rt_t* st, const token_t* tv,
			      const pexpr_t* e)
{
    size_t num = e->len;
    rentry_t r;

    if ((e->len == 0) || !csp_parse_const_expr(st, &tv[e->pos], &num, &r) ||
	(num != e->len)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    return 0;
}

// all the assignments, at most max
NOINLINE static int stmt_parts(csp_rt_t* st, const token_t* tv,
			       const csp_stmt_t* sm, rule_body_part_t* p,
			       int max)
{
    int k;

    if (sm->np > max) {
	if (csp_set_error(st, ERR_TOO_MANY_PARTS))
	    csp_set_err_arg_int(st, 0, max);
	return -1;
    }
    for (k = 0; k < sm->np; k++)
	if ((stmt_part(st, tv, sm, k, &p[k]) < 0) ||
	    ((p[k].idxe.len > 0) && (stmt_expr(st, tv, &p[k].idxe) < 0)) ||
	    (stmt_expr(st, tv, &p[k].rhs) < 0))
	    return -1;
    return sm->np;
}

// The elements after the head: copies of the FULLY BUILT head, so they inherit
// everything its own grammar decided (width, direction, init, a bind). Only the
// head keeps the name -- a continuation with name 0 is invisible to
// lookup_decl_in (`d.name > 0`), so `A` resolves to the head and nothing else,
// with no special case in the lookup every reference goes through.
//
// They land CONTIGUOUSLY above the head, so a caller that needs to vary one
// field per element (a constant's value, next a device's pin) writes it with
// ram_decl_at(st, head + k) instead of this taking a callback.
NOINLINE static int array_replicate(csp_rt_t* st, int head, decl_t type,
				    ivalue_t alen)
{
    int k;

    for (k = 1; k < (int)alen; k++) {
	index_t jx;
	if ((jx = csp_new_decl(st, NULL, type, 0)) == BAD_INDEX)
	    return -1;
	memcpy(ram_decl_at(st, INDEX(jx)), ram_decl_at(st, head),
	       sizeof(csp_decl_t));
	csp_decl_set_name(ram_decl_at(st, INDEX(jx)), 0);
	csp_decl_set_cont(ram_decl_at(st, INDEX(jx)), 1);
    }
    return 0;
}

// One element's port and pin. A device array shares ONE declaration's worth of
// config with its copies, and the port:pin pair is what has to differ -- which
// is possible at all because both live in the per-element STORAGE, seeded from
// the declaration by setup_digital/setup_analog.
NOINLINE static int set_elem_pin(csp_rt_t* st, int di, decl_t type,
				 ivalue_t port, ivalue_t p)
{
    if ((p < 0) || (p >= (1 << PIN_BITS)) ||
	(port < 0) || (port >= (1 << PORT_BITS))) {
	csp_set_error(st, ERR_NUMBER_RANGE);
	return -1;
    }
    if (type == DECL_DIGITAL) {
	{
		csp_decl_t* dp_ = ram_decl_at(st, di);
		csp_decl_set_di_port(dp_, (unsigned)port);
		csp_decl_set_di_pin(dp_, (unsigned)p);
	}
    }
    else {
	{
		csp_decl_t* dp_ = ram_decl_at(st, di);
		csp_decl_set_an_port(dp_, (unsigned)port);
		csp_decl_set_an_pin(dp_, (unsigned)p);
	}
    }
    return 0;
}

// The pins of a device and each element of a device array, symbol k:
//
//   2:13                one pin
//   9:0..9              a range   -- element k gets pin 0+k
//   0:1,4,7             a list    -- element k gets the k-th pin
//   0:1..5,7,9          both, in any order
//   1:1..3,2:1,3,5      SEVERAL PORTS -- a port names the ones after it
//   9:,7..9             a port on its own, pins after the comma
//
// An item is `p:lo..hi', any part of it there or not, a comma after it or
// not (csp.y pin_list). `..hi' alone continues from the last pin named.
//
// A count that does not match the declared length is an ERROR -- ten elements
// over four pins is a typo, and padding or truncating it silently would leave
// elements pointing at pin 0, which is a real pin.
NOINLINE static int stmt_pins(csp_rt_t* st, const token_t* tv,
			      const csp_stmt_t* sm, int sk,
			      int head, decl_t type, ivalue_t alen)
{
    int j = SM_A(sm, sk);
    int b = SM_B(sm, sk);
    ivalue_t port = 0;
    ivalue_t last = -1;
    int k = 0;

    while (j < b) {
	ivalue_t lo = -1, hi = -1, x;

	if (tv[j].t != DOTDOT) {
	    if (stmt_int(st, tv, j, j + 1, &x) < 0)
		return -1;
	    j++;
	    if ((j < b) && (tv[j].t == COLON)) {
		port = x;
		j++;
		if ((j < b) && (tv[j].t != COMMA)) {
		    if (stmt_int(st, tv, j, j + 1, &lo) < 0)
			return -1;
		    j++;
		}
	    }
	    else
		lo = x;
	}
	if ((j < b) && (tv[j].t == DOTDOT)) {
	    if (stmt_int(st, tv, j + 1, j + 2, &hi) < 0)
		return -1;
	    j += 2;
	}
	if ((j < b) && (tv[j].t == COMMA))
	    j++;
	if ((lo >= 0) || (hi >= 0)) {
	    ivalue_t p;

	    if (lo < 0)
		lo = last + 1;
	    if (hi < 0)
		hi = lo;
	    if (hi < lo) {              // `9:5..2` -- descending is a typo
		csp_set_error(st, ERR_NUMBER_RANGE);
		return -1;
	    }
	    for (p = lo; p <= hi; p++) {
		if (k >= (int)alen) {
		    csp_set_error(st, ERR_NUMBER_RANGE);
		    return -1;
		}
		if (set_elem_pin(st, head + k, type, port, p) < 0)
		    return -1;
		k++;
	    }
	    last = hi;
	}
    }
    if (k != (int)alen) {
	csp_set_error(st, ERR_NUMBER_RANGE);   // too few pins for the length
	return -1;
    }
    return 0;
}

NOINLINE static bool_t open_in_block(csp_rt_t* st, const uint8_t* states,
				     int ns, int implicit);
NOINLINE static void close_in_block(csp_rt_t* st);
NOINLINE int asm_rule(csp_rt_t* st, const token_t* tv, size_t n,
		      index_t oix, const rule_body_part_t* part, int np,
		      const pexpr_t* cond);

// The value a #param HOLDS right now, for seeding a declaration that an INIT
// rule is going to assign anyway. Not a fold -- the rule is what makes the live
// value win -- but it keeps cycle 0, and the listing, off a zero: a timer whose
// period is still 0 when csp_input_timer first looks fires immediately and stops
// itself. Only a bare name; anything computed seeds nothing.
NOINLINE static int param_seed(csp_rt_t* st, const token_t* tv,
			       const pexpr_t* e, value_t* vp)
{
    index_t ix;

    if ((e->len != 1) || (tv[e->pos].t != WORD))
	return 0;
    if ((ix = csp_lookup_decl(st, &tv[e->pos].v.str)) == BAD_INDEX)
	return 0;
    if (decl(st, INDEX(ix), type) != DECL_CONSTANT)
	return 0;
    *vp = decl(st, INDEX(ix), cn_init);
    return 1;
}

// Emit one assignment inside a one-shot `#in INIT` block -- the same
// instructions the program would get by writing that block out itself.
//
// This is where a declaration whose value is NOT a constant lands: `#timer Tick
// Period = 1`, `#variable Pt = StepDir`, with Period/StepDir a #param. A param
// must not fold -- a saved setting can change it after the image was built -- so
// the value has to be READ at run time, and INIT is the one cycle where "read it
// once, at startup" is expressible. state_advance leaves INIT at the end of the
// first cycle, so the assignment happens exactly once and the variable is a
// plain variable from then on.
//
// Inside a module the gate lands on the MODULE's State (open_in_block reads
// cs.sx), which is the right one: the member is per instance.
NOINLINE static int asm_decl_init(csp_rt_t* st, const token_t* tv, size_t n,
				  const rule_body_part_t* part)
{
    uint8_t init = STATE_INIT;
    // A declaration may sit INSIDE an #in block, whose gate is still open and
    // whose sdefv the block owns. Ours nests, so put the enclosing one back.
    int      sdef  = st->cs->sdef;
    uint8_t  nsdef = st->cs->n_sdef;
    index_t  mark  = st->cs->in_marker;
    uint8_t  sv[MAX_IN_STATES];
    int merged = 0;
    int r;

    memcpy(sv, st->cs->sdefv, sizeof(sv));

    // Consecutive declarations share ONE gate. Four #params followed by two
    // timers and two variables would otherwise emit four LD+INSTATE pairs for
    // four assignments that all run in the same cycle.
    //
    // "Still the last thing in the stream" needs no flag of its own: the block
    // we closed patched its skip distance to reach the end, so mark + nxt ==
    // ps.nn holds exactly while nothing has been emitted since. Anything at all
    // in between -- another rule, an OP_ENTER for a module -- moves ps.nn and
    // the test fails, which also takes care of the scope changing underneath us.
    //
    // The mark is CHECKED and not merely trusted, because the instruction cursor
    // also moves BACKWARDS: /clear truncates to the ROM baseline, and a module
    // that fails before its #end is rewound wholesale (cs.mod_mark). Neither
    // clears this field, so the mark can outlive what it points at. Reading the
    // opcode back is what makes that safe -- and if a stale mark ever does pass
    // all four tests, it is because it really is an INIT gate that really is the
    // last thing emitted, which is exactly the case worth merging into.
    if (st->cs->dinit_mark != 0) {
	index_t mk = (index_t)(st->cs->dinit_mark - 1);
	if ((mk >= st->rom_nn) && (mk < (index_t)st->ps.nn) &&
	    (csp_iop(st, mk) == OP_INSTATE) &&
	    (instr(st, mk, in_imm) == STATE_INIT) &&
	    ((index_t)(mk + instr(st, mk, in_nxt)) == (index_t)st->ps.nn)) {
	    // PUSH even though no gate was emitted: close_in_block below pops,
	    // and an unbalanced pop closes the block we are standing in. Before
	    // installing the INIT context, so the pop restores the outer one.
	    if (!blk_push(st, mk, BLK_IN, st->ps.line))
		return -1;
	    st->cs->in_marker = mk;
	    st->cs->sdefv[0]  = STATE_INIT;
	    st->cs->n_sdef    = 1;
	    st->cs->sdef      = STATE_INIT;
	    merged = 1;
	}
    }
    if (!merged && !open_in_block(st, &init, 1, 0))
	return -1;
    r = asm_rule(st, tv, n, BAD_INDEX, part, 1, NULL);
    st->cs->dinit_mark = (index_t)(st->cs->in_marker + 1);
    close_in_block(st);
    st->cs->sdef      = sdef;
    st->cs->n_sdef    = nsdef;
    st->cs->in_marker = mark;
    memcpy(st->cs->sdefv, sv, sizeof(sv));
    return r;
}

// '#' 'variable' <name> [<array>] [':' <bits>] <opts> ['=' <init>]
NOINLINE int csp_parse_variable(csp_rt_t* st, token_t* tv, size_t n,
				const csp_stmt_t* sm)
{
    stmt_decl_t d;
    value_t init;
    index_t ix;
    int i;
    int ini = 0;              // the initialiser is an expression

    init.u = 0;
    if (stmt_decl(st, tv, sm, 2, 3, 4, &d) < 0)
	return -1;
    if (sm->act == A_variable_init) {
	// `= <const>' folds into the declaration; anything else is a
	// #param's value, an INIT-time assignment (asm_decl_init)
	if ((ini = csp_init_val(st, tv, SM_A(sm, 6), SM_B(sm, 6), d.opts.vt,
				&init)) < 0) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	ini = !ini;
    }
    // An array's elements all get the same declaration (array_replicate), so
    // there is no one place for a per-element INIT assignment to land.
    if (ini && (d.alen != 1)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    if ((ix = csp_new_udecl(st,&d.name,DECL_VARIABLE)) == BAD_INDEX)
	return -1;
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, d.opts.vt);
	    csp_decl_set_res(dp_, MAKE_RES(d.res));
	    csp_decl_set_dir(dp_, d.opts.dir);
	    csp_decl_set_va_init(dp_, init);
    }

    // bind <buffer> '[' <bit0> ['..' <bit1>] ']'
    // a bound variable is a bit-field view into a buffer (bits, not bytes)
    if (d.bind >= 0) {
	index_t bx;
	ivalue_t b0, b1;
	int j = d.bind + 1;

	if (((bx = csp_lookup_decl(st, &tv[j].v.str)) == BAD_INDEX) ||
	    (decl(st,INDEX(bx),type) != DECL_BUFFER)) {
	    csp_set_error(st, ERR_SYNTAX); return -1;
	}
	b0 = b1 = tv[j+2].v.val.i;
	if (tv[j+3].t == DOTDOT)
	    b1 = tv[j+4].v.val.i;
	// The range is in BITS and nothing downstream re-checks it: ca.bit/ca.len
	// would wrap, and the heap access trusts the view -- a bind past the end
	// of the buffer wrote outside it. The buffer is the bound.
	if ((b0 < 0) || (b1 < b0) || (b0 > MAX_VIEW_BIT) ||
	    ((b1 - b0) + 1 > MAX_RES_BITS) ||
	    (b1 >= (ivalue_t)decl(st, INDEX(bx), bf_nbytes) * 8)) {
	    csp_set_error(st, ERR_NUMBER_RANGE); return -1;
	}
	{
		csp_decl_t* dp_ = ram_decl_at(st,i);
		csp_decl_set_bound(dp_, 1);
		csp_decl_set_ca_id(dp_, INDEX(bx));
		csp_decl_set_ca_bit(dp_, b0);
		csp_decl_set_ca_len(dp_, MAKE_FIELD_LEN((b1-b0)+1));
		csp_decl_set_ca_endian(dp_, d.opts.endian);
	}
    }

    // Made LAST so the copies inherit everything decided above.
    if (array_replicate(st, i, DECL_VARIABLE, d.alen) < 0)
	return -1;

    // `= <expr>` rather than `= <const>`: a #param initialiser, compiled to an
    // INIT-time assignment (see asm_decl_init). The declared init carries the
    // param's current value, so the one cycle before INIT runs -- and the
    // listing -- show what the variable is going to be rather than a zero.
    if (ini) {
	rule_body_part_t b = {0};
	value_t seed;

	memset(&b, 0, sizeof(b));
	b.rhs.pos = SM_A(sm, 6);
	b.rhs.len = SM_B(sm, 6) - SM_A(sm, 6);
	if (param_seed(st, tv, &b.rhs, &seed))
	    csp_decl_set_va_init(ram_decl_at(st,i), seed);
	// asm_rule reads a plain `<var> = <rhs>` lvalue back out of the token
	// vector at rhs.pos-2, and what sits there is DECLARATION syntax
	// (`:32`, an option). Move the name down against the '='; those
	// tokens are already read.
	tv[b.rhs.pos - 2] = tv[SM_A(sm, 1)];
	b.obj    = d.name;
	b.assign = EQ;
	return asm_decl_init(st, tv, n, &b);
    }
    return 0;
}

NOINLINE int csp_parse_rule(csp_rt_t* st, const token_t* tv, size_t n,
			    const csp_stmt_t* sm);
NOINLINE int csp_parse_import(csp_rt_t* st, token_t* tv, int ti, size_t n);

// '#' 'local' <name>[':' <size>] [<opt>+] '=' <expr>
//
// A #local BINDS a formula; it is not a variable you assign. So the head is the
// ordinary variable grammar with the '= <const>' cut off, and what follows the
// '=' is compiled as a RULE with an always-true condition, emitted right here.
// That is the whole "prologue": locals must be declared before they are used
// (a forward reference simply does not resolve), so declaration order IS
// evaluation order, and no separate phase is needed.
//
// Its leaf is single-buffered (BUF_F_LOCAL), which is what lets the rules below
// read the value this cycle instead of the previous one.
// '#' 'local' <name>[':'<bits>] [<type>] 'in'  -- inside a #module only.
//
// A #local whose formula the INSTANCE supplies: `#M m X <- expr`. Same status
// as any #local -- a formula, settled in the cycle it is computed, readable
// only inside the module -- but the formula is per instance, so it cannot be
// compiled into the module body the instances share. csp_parse_object puts
// it in front of the instance's OP_NEW instead, as a plain rule, and the body
// that runs straight after it sees this cycle's value.
//
// That is what a `<-' into a #variable cannot do between instances: it is
// gated on "changed this cycle" but reads the value committed the cycle
// before, so it copies the PREVIOUS value -- and once the source stops moving
// it never runs again. A local-in has no gate, no copy and no extra cycle.
//
// It keeps its NAME, unlike a formula #local: the instance binds it by name,
// and /list has to give it back.
//
// `#local X in = <const>' gives the value an instance that does not bind it
// reads. Without a default, an instance that leaves it unbound is an error:
// it would read 0 for ever, which looks like a value and is not one. The
// default is written by csp_parse_object, in the place a binding would be --
// never by the module body, which would overwrite a binding in the first
// cycle.
//
// HAS A DEFAULT is recorded as dir = DIR_INOUT: "in, and has a value of its
// own". There is no spare bit in a declaration, and a local is never both an
// input and an output in the pin sense, so the two-bit dir field has the room.
// is_local_in tests DIR_IN as a bit, which both satisfy.
// `#local X in [= <default>]': the instance binds it. The default, tv[dflt]
// .. tv[dend-1], if dend > dflt.
NOINLINE static int local_in(csp_rt_t* st, const token_t* tv,
			     const stmt_decl_t* d, int dflt, int dend)
{
    index_t ix;
    int i;
    value_t init;

    init.u = 0;
    if (d->opts.dir != DIR_IN) {
	csp_set_error(st, ERR_SYNTAX);      // no `=` and no `in`: nothing
	return -1;
    }
    if (st->cs->mdef == BAD_INDEX) {
	csp_set_error(st, ERR_LOCAL_IN_WHERE);
	return -1;
    }
    if (dend > dflt) {
	rentry_t rc;
	size_t num = dend - dflt;
	if (!csp_parse_const_expr(st, &tv[dflt], &num, &rc) || !rc.I ||
	    ((int) num != dend - dflt)) {
	    csp_set_error(st, ERR_SYNTAX);  // a default is a constant
	    return -1;
	}
	init = rc.val;
	if ((d->opts.vt == V_FLOAT) && (rc.vt == V_INTEGER))
	    init.u = fv_to_ieee(op_CVTIF(rc.val.i));
    }
    if (def_lookup_local(st, &d->name) != BAD_INDEX) {
	if (csp_set_error(st, ERR_ALREADY_DEFINED)) {
	    csp_set_err_arg_rostr(st, 0, ros_local);
	    csp_set_err_arg_tstr(st, 1, &d->name);
	}
	return -1;
    }
    if ((ix = csp_new_udecl(st, &d->name, DECL_VARIABLE)) == BAD_INDEX)
	return -1;
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, d->opts.vt);
	    csp_decl_set_res(dp_, MAKE_RES(d->res));
	    csp_decl_set_dir(dp_, (dend > dflt) ? DIR_INOUT : DIR_IN);
	    csp_decl_set_local(dp_, 1);
	    csp_decl_set_va_init(dp_, init);
    }
    return 0;
}

// '#' 'local' <name> [':' <bits>] <opts> ['=' <formula>]
NOINLINE int csp_parse_local(csp_rt_t* st, token_t* tv, size_t n,
			     const csp_stmt_t* sm)
{
    stmt_decl_t d;
    index_t ix;
    int i, r, eq;

    if (stmt_decl(st, tv, sm, -1, 2, 3, &d) < 0)
	return -1;
    if (d.bind >= 0) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    if (sm->act == A_local)                // `#local X in`
	return local_in(st, tv, &d, 0, 0);
    eq = SM_A(sm, 4);
    if (d.opts.dir == DIR_IN)              // `#local X in = <default>`
	return local_in(st, tv, &d, SM_A(sm, 5), SM_B(sm, 5));
    // A LOCAL'S NAME DOES NOT GO IN ram_str.
    //
    // It is needed only while this module is parsed: nothing outside may read a
    // local, the listings generate $N, and /state skips it. Keeping it in the
    // declaration would spend part of the 512-byte ceiling NAMEID_BITS puts on
    // all names, ROM and RAM together -- which is what lib/analog.csp was
    // running into. It goes in the #define buffer instead, and is rolled back
    // at #end.
    //
    // Duplicate check first, by hand: csp_new_udecl does it by NAME, and the
    // declaration this makes has none.
    if (def_lookup_local(st, &d.name) != BAD_INDEX) {
	if (csp_set_error(st, ERR_ALREADY_DEFINED)) {
	    csp_set_err_arg_rostr(st, 0, ros_local);
	    csp_set_err_arg_tstr(st, 1, &d.name);
	}
	return -1;
    }
    // `#local X out = <formula>': the same formula, but it keeps its NAME and
    // may be read from outside as obj.X -- by a binding on another instance's
    // line, a rule, a #local of the program. In a module only: a global
    // #local is already readable everywhere.
    if (d.opts.dir == DIR_OUT) {
	if (st->cs->mdef == BAD_INDEX) {
	    csp_set_error(st, ERR_LOCAL_IN_WHERE);
	    return -1;
	}
	if ((ix = csp_new_udecl(st, &d.name, DECL_VARIABLE)) == BAD_INDEX)
	    return -1;
    }
    else {
	// A named declaration is still made when there is no define buffer to
	// hold the name (CSP_DEFINE_BYTES 0): correctness first, space second.
	//
	// NULL, not an empty tstr_t: csp_new_decl tests the POINTER, so an
	// empty string still goes through new_string and spends two bytes.
	if (def_add_local_probe(st)) {
	    if ((ix = csp_new_decl(st, NULL, DECL_VARIABLE, 0)) == BAD_INDEX)
		return -1;
	    if (def_add_local(st, &d.name, INDEX(ix)) < 0)
		return -1;
	}
	else if ((ix = csp_new_udecl(st, &d.name, DECL_VARIABLE)) == BAD_INDEX)
	    return -1;
    }
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, d.opts.vt);
	    csp_decl_set_res(dp_, MAKE_RES(d.res));
	    csp_decl_set_dir(dp_, d.opts.dir);
	    csp_decl_set_local(dp_, 1);
	    csp_decl_set_va_init(dp_, (value_t){ .i = 0 });
    }

    // The formula, as a rule -- but a rule body is `<name> = <expr>`, and what
    // sits between the name and the '=' here is DECLARATION syntax (':8', an
    // option) that pat_body has no grammar for. Move the name down against the
    // '=' and parse from there; the head tokens have already been consumed by
    // the pmatch above, so overwriting one costs nothing. When there is no
    // ':res' the name is already in place and this is a self-assignment.
    tv[eq-1] = tv[SM_A(sm, 1)];
    // The name is already declared, so a #local whose formula mentions ITSELF
    // resolves -- and reads its own previous value, which is defined (if odd)
    // rather than an error: it is the accumulator a plain variable can express.
    st->cs->local_def = (index_t)(i + 1);   // allow the one assignment that defines it
    {
	csp_stmt_t f;                       // the rule `<name> = <formula>'

	f.act = A_rule;
	f.np = 1;
	f.part[0].iv = IV(eq - 1, SM_B(sm, 5));
	f.part[0].op = (uint8_t) eq;
	r = csp_parse_rule(st, tv, n, &f);
    }
    st->cs->local_def = 0;
    return r;
}

// The elements of `{ v0, v1, ... }', tv[a] .. tv[b-1] with the braces, each
// a constant of type vt; written to head + k unless head < 0, which only
// COUNTS -- that is what lets the length be known before the declarations
// that hold the values exist. A comma inside parentheses is an argument's.
NOINLINE static int init_list(csp_rt_t* st, const token_t* tv, int a, int b,
			      uint8_t vt, int head, int* np)
{
    int nv = 0;
    int j = a + 1;

    while (j < b - 1) {
	int e = j, depth = 0;
	value_t v;

	while ((e < b - 1) && ((depth > 0) || (tv[e].t != COMMA))) {
	    if (tv[e].t == LP) depth++;
	    else if (tv[e].t == RP) depth--;
	    e++;
	}
	if (csp_const_val(st, tv, j, e, vt, &v) < 0) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	if (head >= 0)
	    csp_decl_set_cn_init(ram_decl_at(st, head + nv), v);
	nv++;
	j = e + 1;
    }
    *np = nv;
    return 0;
}

// Write a param's live value as well as its declaration. Before csp_rt_start
// there are no slots yet -- csp_rt_start seeds them, and applies the ROM
// overrides -- so this is a no-op then and the value arrives that way instead.
NOINLINE static void set_param_value(csp_rt_t* st, index_t di, value_t v)
{
    value_t* iptr;
    value_t* optr;
    if (!st->started)
	return;
    csp_dio_slots(st, MAKE_INDEX(0, di), &iptr, &optr);
    *iptr = *optr = v;
    // `#param Kp = 9` sets a param exactly as `> Kp = 9` does, so it records the
    // same way. Reached only by a RE-declaration -- the declaration that creates
    // a param goes through csp_new_udecl and never comes here -- so a program's
    // own `#param` lines do not fill the store with their own defaults.
    csp_settings_record(st, MAKE_XINDEX(XOBJ_GLOBAL, di), PART_VAL, v);
}

// `#param` and `#constant` share this. A param is the same declaration with the
// `local` bit set -- rules may not assign to it, and it is not folded.
//
//   '#' 'constant' <name> [<array>] [':' <bits>] <opts> '=' (<const> | '{' ...)
//   '#' 'param' <name> [':' <bits>] <opts> '=' <const>
NOINLINE static int parse_constant(csp_rt_t* st, const token_t* tv,
				   const csp_stmt_t* sm, int is_param)
{
    stmt_decl_t d;
    value_t init;
    index_t ix;
    int i, nv = 0;
    int k = is_param ? 5 : 6;         // the initialiser's symbol
    int list;

    init.u = 0;
    if ((is_param && (sm->act != A_param_init)) ||
	(stmt_decl(st, tv, sm, is_param ? -1 : 2, is_param ? 2 : 3,
		   is_param ? 3 : 4, &d) < 0))
	goto syntax;
    if (d.bind >= 0)
	goto syntax;
    list = (tv[SM_A(sm, k)].t == LBRACE);

    // `= { v0, v1, ... }`. Counted first, so a length that disagrees with the
    // list is caught before any declaration is made -- a mistake, not something
    // to pad or truncate silently.
    if (list) {
	if (init_list(st, tv, SM_A(sm, k), SM_B(sm, k), d.opts.vt, -1, &nv) < 0)
	    return -1;
	if ((d.alen > 1) && (nv != d.alen)) {
	    csp_set_error(st, ERR_NUMBER_RANGE);
	    return -1;
	}
	if (d.alen == 1)
	    d.alen = nv;              // `#constant A = {..}` -- the list sets it
    }
    else if (csp_const_val(st, tv, SM_A(sm, k), SM_B(sm, k), d.opts.vt,
			   &init) < 0)
	goto syntax;

    // A #param may be re-declared, and that is the whole mechanism for SETTING
    // one: a config file, or a line at the prompt, carries `#param Kp = 9` and
    // it lands on the param that is already there. Three outcomes:
    //
    //   name is free            an ordinary declaration
    //   a RAM param             its cn.init is overwritten -- durable, and it
    //                           is what /save already writes
    //   a ROM-baked param       flash cannot be written, so a RAM SHADOW is
    //                           declared instead; csp_rt_start finds it by name
    //                           and applies it onto the ROM param's slot. The
    //                           shadow rides into EEPROM as any RAM decl does.
    //
    // Anything else -- the name taken by something that is not a param -- is
    // still ERR_ALREADY_DEFINED, which csp_new_udecl reports below.
    if (is_param) {
	index_t px = csp_lookup_decl_local(st, &d.name);
	if ((px != BAD_INDEX) &&
	    (decl(st, INDEX(px), type) == DECL_CONSTANT) &&
	    decl(st, INDEX(px), local)) {
	    // The width and type are what any already-compiled rule was built
	    // against, so a re-declaration may not change them.
	    if ((GET_RES(decl(st, INDEX(px), res)) != d.res) ||
		(decl(st, INDEX(px), vt) != d.opts.vt)) {
		if (csp_set_error(st, ERR_PARAM_SHAPE))
		    csp_set_err_arg_tstr(st, 0, &d.name);
		return -1;
	    }
	    if (INDEX(px) >= st->rom_nd) {          // RAM: write it in place
		csp_decl_set_cn_init(ram_decl_at(st, INDEX(px)), init);
		set_param_value(st, INDEX(px), init);
		return 0;
	    }
	    // ROM: fall through and declare the shadow.
	    if ((ix = csp_new_decl(st, &d.name, DECL_CONSTANT, 0)) == BAD_INDEX)
		return -1;
	    i = INDEX(ix);
	    {
	    	csp_decl_t* dp_ = ram_decl_at(st,i);
		    csp_decl_set_vt(dp_, d.opts.vt);
		    csp_decl_set_res(dp_, MAKE_RES(d.res));
		    csp_decl_set_local(dp_, 1);
		    csp_decl_set_cn_init(dp_, init);
	    }
	    set_param_value(st, INDEX(px), init);
	    return 0;
	}
    }

    if ((ix = csp_new_udecl(st,&d.name,DECL_CONSTANT)) == BAD_INDEX)
	return -1;
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, d.opts.vt);
	    csp_decl_set_res(dp_, MAKE_RES(d.res));
	    csp_decl_set_local(dp_, is_param ? 1 : 0);
	    csp_decl_set_cn_init(dp_, init);
    }

    if (array_replicate(st, i, DECL_CONSTANT, d.alen) < 0)
	return -1;
    // Second pass: this one writes. The head is element 0 like any other.
    if (list)
	return init_list(st, tv, SM_A(sm, k), SM_B(sm, k), d.opts.vt, i, &nv);
    return 0;
syntax:
    csp_set_error(st, ERR_SYNTAX);
    return -1;
}

NOINLINE int csp_parse_constant(csp_rt_t* st, const token_t* tv,
				const csp_stmt_t* sm)
{
    return parse_constant(st, tv, sm, 0);
}

// '#' 'param' <name>[':' <size>] [<opt>*] '=' <const>
//
// A tunable: it reads like a constant and is written from OUTSIDE the program --
// an immediate `> Kp = 7`, a config channel -- never by a rule. The value is
// therefore not foldable, which is the whole difference from #constant at the
// point of use (see push_var).
NOINLINE int csp_parse_param(csp_rt_t* st, const token_t* tv,
			     const csp_stmt_t* sm)
{
    return parse_constant(st, tv, sm, 1);
}



// '#' 'digital' <name> [<array>] <opts> <pins>
NOINLINE int csp_parse_digital(csp_rt_t* st, const token_t* tv,
			       const csp_stmt_t* sm)
{
    decl_opts_t opts;
    index_t ix;
    int i;
    ivalue_t alen = 1;

    opts.bits = 0;
    // `#digital X:1': no width on a pin, and no pin is no device
    if ((sm->act != A_digital_pins) || !SM_EMPTY(sm, 3)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    if ((stmt_array(st, tv, sm, 2, &alen) < 0) ||
	(stmt_opts(st, tv, sm, 4, &opts) < 0))
	return -1;
    if (opts.dir == 0) opts.dir = DIR_IN;

    if ((ix = csp_new_udecl(st, &tv[SM_A(sm, 1)].v.str, DECL_DIGITAL)) ==
	BAD_INDEX)
	return -1;
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_res(dp_, MAKE_RES(1));
	    csp_decl_set_dir(dp_, opts.dir);
	    csp_decl_set_di_pullup(dp_, opts.pullup);
	    csp_decl_set_di_pulldown(dp_, opts.pulldown);
	    csp_decl_set_di_invert(dp_, opts.invert);
	    // An interrupt is a property of the pin, like the pull. `#digital
	    // Drdy in falling 2:13` is the whole of it: the trigger arms the
	    // source and the guard is Drdy.fired. See doc/EVENTS.md.
	    csp_decl_set_di_irq(dp_, opts.trig);
	    csp_decl_set_di_soft(dp_, opts.soft);
    }
    if (array_replicate(st, i, DECL_DIGITAL, alen) < 0)
	return -1;
    return stmt_pins(st, tv, sm, 5, i, DECL_DIGITAL, alen);
}



//'#' 'analog' <name> [<array>] [':'<size>] [<opt>*] <pins>
//   <opt> := 'in' | 'out' | 'inout' | 'pwm' | 'float' | 'signed' | 'unsigned'
NOINLINE int csp_parse_analog(csp_rt_t* st, const token_t* tv,
			      const csp_stmt_t* sm)
{
    decl_opts_t opts;
    index_t ix;
    int i;
    ivalue_t alen = 1;
    ivalue_t res = 10;

    opts.bits = 0;
    // UNSIGNED by default, unlike a #variable: a converter delivers counts,
    // 0..2^res-1. `integer` is the opt-in for a reading about a rest point,
    // and means centred -- csp_lib_ain puts half scale at 0.
    opts.vt = V_UNSIGNED;
    if (sm->act != A_analog_pins) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    if ((stmt_array(st, tv, sm, 2, &alen) < 0) ||
	(stmt_res(st, tv, sm, 3, &res) < 0) ||
	(stmt_opts(st, tv, sm, 4, &opts) < 0))
	return -1;
    if (opts.dir == 0) opts.dir = DIR_IN;
    if (check_res(st, res) < 0)
	return -1;
    if ((ix = csp_new_udecl(st, &tv[SM_A(sm, 1)].v.str, DECL_ANALOG)) ==
	BAD_INDEX)
	return -1;
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, opts.vt);
	    csp_decl_set_res(dp_, MAKE_RES(res));
	    csp_decl_set_dir(dp_, opts.dir);
	    csp_decl_set_an_pwm(dp_, opts.pwm);
	    csp_decl_set_an_endian(dp_, opts.endian);
	    csp_decl_set_an_irq(dp_, opts.trig);
	    csp_decl_set_an_soft(dp_, opts.soft);
    }
    if (array_replicate(st, i, DECL_ANALOG, alen) < 0)
	return -1;
    return stmt_pins(st, tv, sm, 5, i, DECL_ANALOG, alen);
}



// '#' 'timer' <name> (<period-ms> | <expr>) ['=' <running>]
NOINLINE int csp_parse_timer(csp_rt_t* st, token_t* tv, size_t n,
			     const csp_stmt_t* sm)
{
    tstr_t name = tv[SM_A(sm, 1)].v.str;
    value_t period, init;
    index_t tm, tx;
    int i, is_const;

    init.i = 0;
    period.u = 0;
    // a constant period folds; a #param's is assigned in INIT
    if ((is_const = csp_init_val(st, tv, SM_A(sm, 2), SM_B(sm, 2), V_INTEGER,
				 &period)) < 0) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    if ((sm->act == A_timer_init) &&
	(csp_const_val(st, tv, SM_A(sm, 4), SM_B(sm, 4), V_INTEGER,
		       &init) < 0)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    if (st->ps.err != ERR_OK)     // a bad name inside the period
	return -1;
    if ((tm = csp_new_udecl(st,&name,DECL_TIMER)) == BAD_INDEX)
	return -1;
    tx = csp_new_decl(st, NULL, DECL_VARIABLE,0);
    if (tx != tm+1) {
	csp_set_error(st, ERR_INTERNAL_ERROR);
	return -1;
    }
    i = INDEX(tx);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, V_UNSIGNED);
	    csp_decl_set_res(dp_, MAKE_RES(32));
	    csp_decl_set_va_init(dp_, (value_t){ .u = 0 });
    }

    i = INDEX(tm);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, V_TIMER);
	    csp_decl_set_tm_fired(dp_, 0);
	    csp_decl_set_tm_init(dp_, init.i);
	    csp_decl_set_tm_period(dp_, period.u);
    }

    // `#timer Tick Period = 1` with Period a #param: the period is not a
    // constant, so it becomes `Tick.period = Period` in INIT -- exactly what a
    // program with a tunable period had to write by hand. The declaration keeps
    // the param's CURRENT value so cycle 0 (which runs before INIT's rule) has a
    // real period to count against; the rule then puts the live one in.
    if (!is_const) {
	RO_TSTR(pname, ros_period);
	rule_body_part_t b = {0};
	value_t seed;

	b.rhs.pos = SM_A(sm, 2);
	b.rhs.len = SM_B(sm, 2) - SM_A(sm, 2);
	if (param_seed(st, tv, &b.rhs, &seed))
	    csp_decl_set_tm_period(ram_decl_at(st,i), seed.u);
	b.obj    = name;
	b.fld    = pname;          // -> PART_PERIOD, via part_from_tstr
	b.assign = EQ;
	return asm_decl_init(st, tv, n, &b);
    }
    return 0;
}

// '#' 'can' <name>[':'<size>] [<opt>*] <can-bit>
// <opt> := 'in' | 'out' | 'inout' | 'float' | 'signed' | 'unsigned'
//
// <can-bit> :=
//  <frame-id> '[' <bit-pos> ']'
//  <frame-id> '[' <bit-pos> '..' <bit-pos> ']'
//
NOINLINE int csp_parse_field(csp_rt_t* st, const token_t* tv,
			     const csp_stmt_t* sm)
{
    struct {
	tstr_t name, frame;
	ivalue_t res, bit0, bit1;
	decl_opts_t opts;
    } d;
    index_t ix, idx;
    int i, len;
    int k = SM_A(sm, 6);          // the bit range

    d.name = tv[SM_A(sm, 1)].v.str;
    d.frame = tv[SM_A(sm, 4)].v.str;
    d.opts.bits = 0;
    d.res = 1;  // single bit is default ok?
    d.bit0 = tv[k].v.val.i;
    d.bit1 = (tv[k + 1].t == DOTDOT) ? tv[k + 2].v.val.i : -1;
    if ((stmt_res(st, tv, sm, 2, &d.res) < 0) ||
	(stmt_opts(st, tv, sm, 3, &d.opts) < 0))
	return -1;
    // The frame must already be declared: a field is a view into it, and the
    // buffer carries the id, the size and the direction.
    if ((idx = csp_lookup_decl(st, &d.frame)) == BAD_INDEX) {
	csp_set_error(st, ERR_VARIABLE_NOT_DECLARED);
	return -1;
    }
    // Any buffer will do. A field is a bit window into storage, and the
    // transport says how that storage reaches the outside world -- which is
    // none of the window's business. Requiring TR_CAN here refused every field
    // over a plain RAM buffer, and did it through ERR_NOT_A_MODULE with no
    // argument set, so the message read "word  not a module". Everything that
    // is actually CAN-specific (arrival flags, sending on change) is already
    // guarded on transport where it happens.
    if (decl(st, INDEX(idx), type) != DECL_BUFFER) {
	if (csp_set_error(st, ERR_NOT_A_BUFFER))
	    csp_set_err_arg_tstr(st, 0, &d.frame);
	return -1;
    }
    if ((ix = csp_new_udecl(st, &d.name, DECL_FIELD)) == BAD_INDEX)
	return -1;
    if ((d.bit0 >= 0) && (d.bit1 >= d.bit0))
	len = (d.bit1 - d.bit0)+1;
    else if ((d.res > 0) && (d.bit0 >= 0))
	len = d.res;
    else {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    // No type named. Nothing set one at all before this, so the field came out
    // V_VOID and every read of it printed `???` -- `#field Flag:1 F[9]`, the
    // most ordinary field there is, was simply unusable. A field always has a
    // width, its window, so by the rule of every other leaf it is unsigned
    // unless it says `integer`.
    if (d.opts.vt == V_VOID) {
	d.opts.vt = default_vt(1);
    }
    // ca.bit is 9 bits and ca.len 5, so a wider field or a higher start bit
    // wrapped instead of being refused. setup_field then checks the range
    // against the frame it views.
    if ((d.bit0 > MAX_VIEW_BIT) || (len > MAX_RES_BITS)) {
	csp_set_error(st, ERR_NUMBER_RANGE);
	return -1;
    }

    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_res(dp_, MAKE_RES(d.res)); // same as len?
	    csp_decl_set_vt(dp_, d.opts.vt);
	    csp_decl_set_dir(dp_, d.opts.dir);
	    csp_decl_set_ca_id(dp_, INDEX(idx));   // the #buffer decl
	    csp_decl_set_ca_bit(dp_, d.bit0);
	    csp_decl_set_ca_len(dp_, MAKE_FIELD_LEN(len));
	    csp_decl_set_ca_endian(dp_, d.opts.endian);
    }
    // The field inherits its direction from the frame unless it says otherwise:
    // a frame is read or written as a whole, so per-field dir is rarely wanted.
    if (csp_decl_get_dir(ram_decl_at(st,i)) == 0)
	csp_decl_set_dir(ram_decl_at(st,i), decl(st, INDEX(idx), dir));
    return 0;
}

// '#' 'buffer' <name> ':' <size> [<opt>*] ['can' <frame-id>]
// Heap-backed storage. Used directly like a variable (whole buffer = value);
// later mapped with bit-field views (#variable X:n bind Buf[a..b], #field).
//
// The size is always in BYTES -- a #buffer is a byte container, whatever its
// transport. One rule for plain and CAN alike (a frame's size is its DLC, also
// bytes). Sub-byte widths are not a buffer's job: use #variable for a masked
// scalar (it carries its own bit width) and #field for a bit-view into a buffer.
//   #buffer Buf:2                  2 bytes (16 bits)
//   #buffer F201:8  in  can 0x201  8 bytes, classic frame
//   #buffer Fbig:64 out can 0x300  64 bytes, CAN FD
// '#' 'route' <src> <dst>
//
// Both buffers must already be declared: a route joins two things, it does not
// create either. Naming one that is not a buffer is the mistake worth catching
// -- `#route Keys Led` reads fine and would otherwise pair a stream with a pin.
NOINLINE int csp_parse_route(csp_rt_t* st, const token_t* tv,
			     const csp_stmt_t* sm)
{
    struct { tstr_t src, dst; } d;
    xindex_t sx, dx;
    index_t ix;
    int i;

    // to the grammar an object line, `route' an instance of nothing: its
    // two names, and nothing after them
    if ((sm->np != 1) || (sm->part[0].op != STMT_NO_OP) ||
	(IV_B(sm->part[0].iv) - IV_A(sm->part[0].iv) != 1) ||
	(tv[IV_A(sm->part[0].iv)].t != WORD)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    d.src = tv[SM_A(sm, 1)].v.str;
    d.dst = tv[IV_A(sm->part[0].iv)].v.str;
    if (((sx = csp_lookup_decl(st, &d.src)) == BAD_INDEX) ||
	(decl(st, INDEX(sx), type) != DECL_BUFFER)) {
	if (csp_set_error(st, ERR_NOT_A_BUFFER))
	    csp_set_err_arg_tstr(st, 0, &d.src);
	return -1;
    }
    if (((dx = csp_lookup_decl(st, &d.dst)) == BAD_INDEX) ||
	(decl(st, INDEX(dx), type) != DECL_BUFFER)) {
	if (csp_set_error(st, ERR_NOT_A_BUFFER))
	    csp_set_err_arg_tstr(st, 0, &d.dst);
	return -1;
    }
    if (sx == dx) {
	csp_set_error(st, ERR_SYNTAX);   // a route to itself is a loop
	return -1;
    }
    {
	const tstr_t none = { .ptr = NULL, .len = 0 };
	if ((ix = csp_new_decl(st, &none, DECL_ROUTE, 0)) == BAD_INDEX)
	    return -1;
    }
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_rt_src(dp_, XIDX(sx));
	    csp_decl_set_rt_dst(dp_, XIDX(dx));
    }
    return 0;
}

// `can Id', `tcp Port': the endpoint by name. A global integer #param, and
// what the constant holds is a reference to it (CSP_EP_PARAM).
static int ep_param(csp_rt_t* st, tstr_t* name, uint32_t* ep)
{
    index_t px = csp_lookup_decl(st, name);

    // Global: the value is read once for the node, not per instance, so a
    // buffer inside a #module cannot take one.
    if ((px == BAD_INDEX) || (st->cs->mdef != BAD_INDEX) ||
	(decl(st, INDEX(px), type) != DECL_CONSTANT) ||
	!decl(st, INDEX(px), local) ||
	(CSP_MASK(decl(st, INDEX(px), vt), TYPE_BITS) == V_STRING) ||
	(CSP_MASK(decl(st, INDEX(px), vt), TYPE_BITS) == V_FLOAT)) {
	csp_set_error(st, ERR_EP_PARAM);
	return -1;
    }
    *ep = CSP_EP_PARAM | INDEX(px);
    return 0;
}

// a number, or a name that folds to one (a #define, a #constant); with ref,
// a name that does not (a #param) is taken by name instead
NOINLINE static int buf_num(csp_rt_t* st, const token_t* tv, int j,
			    ivalue_t* v, tstr_t* ref)
{
    value_t x;

    if (ref && (tv[j].t == WORD) &&
	(csp_const_val(st, tv, j, j + 1, V_INTEGER, &x) < 0)) {
	*ref = tv[j].v.str;
	*v = 0;
	return 0;
    }
    return stmt_int(st, tv, j, j + 1, v);
}

// '#' 'buffer' <name> [':' <bytes>] <opts> [<transport>]
NOINLINE int csp_parse_buffer(csp_rt_t* st, const token_t* tv,
			      const csp_stmt_t* sm)
{
    struct {
	tstr_t name;
	ivalue_t res;
	decl_opts_t opts;
	ivalue_t frameid;
	tstr_t can_ref;
	ivalue_t i2c_bus, i2c_addr, i2c_reg;
	ivalue_t spi_bus, spi_cmd;
	struct { ivalue_t port, pin; } spi_cs, ow_pin;
	ivalue_t net_ip, net_port;
	tstr_t port_ref;
	ivalue_t net_kind;
	ivalue_t uart_unit, uart_baud;
	ivalue_t con_kind, sms_kind;
	tstr_t sms_owner, sms_pin;
	ivalue_t ow_kind;
	tstr_t ow_rom;
    } d;
    index_t ix;
    uint32_t nbytes;
    uint32_t xref;
    uint8_t transport;
    index_t ow_rom_ix = BAD_INDEX;   // onewire: the #param with the ROM id
    uint32_t port = 0;               // udp, tcp: the port, or CSP_EP_PARAM | it
    int i;
    int j = SM_A(sm, 4);             // the transport, if there is one

    memset(&d, 0, sizeof(d));
    d.name = tv[SM_A(sm, 1)].v.str;
    d.res = 8;                   // default 8 bytes (a full classic CAN frame;
				 // plain buffers default the same, for uniformity)
    // -1 is "this clause did not appear", for each transport. NOT 0: a bus
    // number of 0 is legal.
    d.frameid = -1;              // no 'can' clause seen
    d.i2c_bus = -1;              // no 'i2c'
    d.spi_bus = -1;              // no 'spi'
    d.net_port = -1;             // no 'udp' and no 'tcp'
    d.net_kind = -1;
    d.uart_unit = -1;            // no 'uart'
    d.con_kind = -1;             // no 'console' and no 'repl'
    d.sms_kind = -1;             // no 'sms'
    d.ow_kind = -1;              // no 'onewire'
    d.opts.vt = V_UNSIGNED;      // raw bits -> unsigned by default
    if ((stmt_res(st, tv, sm, 2, &d.res) < 0) ||
	(stmt_opts(st, tv, sm, 3, &d.opts) < 0))
	return -1;
    // the transport, csp.y buftype: one of them, its operands in place
    if (!SM_EMPTY(sm, 4)) {
	int nt = SM_B(sm, 4) - j;     // its tokens, the keyword too
	int r = 0;

	switch (tv[j].t) {
	case T_CAN:
	    r = buf_num(st, tv, j + 1, &d.frameid, &d.can_ref);
	    if (d.can_ref.len > 0)
		d.frameid = 0;   // by name: the clause is there all the same
	    break;
	case T_I2C:
	    r = ((buf_num(st, tv, j + 1, &d.i2c_bus, NULL) < 0) ||
		 (buf_num(st, tv, j + 2, &d.i2c_addr, NULL) < 0) ||
		 (buf_num(st, tv, j + 3, &d.i2c_reg, NULL) < 0)) ? -1 : 0;
	    break;
	case T_SPI:
	    r = ((buf_num(st, tv, j + 1, &d.spi_bus, NULL) < 0) ||
		 (buf_num(st, tv, j + 2, &d.spi_cs.port, NULL) < 0) ||
		 (buf_num(st, tv, j + 4, &d.spi_cs.pin, NULL) < 0) ||
		 (buf_num(st, tv, j + 5, &d.spi_cmd, NULL) < 0)) ? -1 : 0;
	    break;
	case T_UDP:
	case T_TCP:
	    d.net_kind = tv[j].t;
	    r = buf_num(st, tv, j + 1, &d.net_port, &d.port_ref);
	    if (d.port_ref.len > 0)
		d.net_port = 0;
	    if ((r == 0) && (nt == 3))     // the address, by number or name
		r = buf_num(st, tv, j + 2, &d.net_ip, NULL);
	    break;
	case T_UART:
	    r = buf_num(st, tv, j + 1, &d.uart_unit, NULL);
	    if ((r == 0) && (nt == 3))
		r = buf_num(st, tv, j + 2, &d.uart_baud, NULL);
	    break;
	case T_CONSOLE:
	case T_REPL:
	    d.con_kind = tv[j].t;
	    break;
	case T_SMS:
	    d.sms_kind = T_SMS;
	    d.sms_owner = tv[j + 1].v.str;
	    if (nt == 3)
		d.sms_pin = tv[j + 2].v.str;
	    break;
	case T_ONEWIRE:
	    d.ow_kind = T_ONEWIRE;
	    r = ((buf_num(st, tv, j + 1, &d.ow_pin.port, NULL) < 0) ||
		 (buf_num(st, tv, j + 3, &d.ow_pin.pin, NULL) < 0)) ? -1 : 0;
	    d.ow_rom = tv[j + 4].v.str;
	    break;
	default:
	    r = -1;
	    break;
	}
	if (r < 0) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
    }

    // which transport: the clause that appeared
    {
	if (d.frameid >= 0)        transport = TR_CAN;
	else if (d.i2c_bus >= 0)   transport = TR_I2C;
	else if (d.spi_bus >= 0)   transport = TR_SPI;
	// One clause, two transports: the keyword the pattern captured is the
	// only thing that differs. Everything below -- the port range, the
	// address, the constant pair -- is shared, which is the point of them
	// having the same surface.
	else if (d.net_kind == T_UDP)     transport = TR_UDP;
	else if (d.net_kind == T_TCP)     transport = TR_TCP;
	else if (d.uart_unit >= 0)        transport = TR_UART;
	// Which END of the console wire. The pattern captured the keyword itself,
	// so this is the one place the two are told apart.
	else if (d.con_kind == T_CONSOLE) transport = TR_CONSOLE;
	else if (d.con_kind == T_REPL)    transport = TR_REPL;
	else if (d.sms_kind >= 0)         transport = TR_SMS;
	else if (d.ow_kind >= 0)          transport = TR_ONEWIRE;
	else                       transport = TR_NONE;
    }

    // #buffer size is BYTES, always -- one rule for every transport. bf.nbytes
    // (the internal storage width) is that byte count. Cap at 1023 bytes (10
    // bits); a CAN FD frame is 64, which is the cap for that transport.
    nbytes = (uint32_t)d.res;
    if ((d.res == 0) || (d.res > 1023) ||
	((transport == TR_CAN) && (d.res > 64))) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }

    // Endpoint ranges, checked HERE rather than at setup: a bad address is a
    // typo in a source line, and the compiler is where a typo gets a line
    // number. csp_buf_setup runs long after the text is gone.
    switch (transport) {
    case TR_CAN:
	xref = (uint32_t)d.frameid;
	if ((d.can_ref.len > 0) && (ep_param(st, &d.can_ref, &xref) < 0))
	    return -1;
	break;
    case TR_I2C:
	// 7-bit addressing. The 10-bit mode exists and nothing here speaks it,
	// so an address above 0x7f is refused rather than truncated.
	if ((d.i2c_bus > 15) || (d.i2c_addr < 0) || (d.i2c_addr > 0x7f) ||
	    (d.i2c_reg < 0) || (d.i2c_reg > 0xff)) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	xref = TR_I2C_XREF(d.i2c_bus, d.i2c_addr, d.i2c_reg);
	break;
    case TR_SPI:
	if ((d.spi_bus > 15) || (d.spi_cs.port > 15) || (d.spi_cs.pin > 31) ||
	    (d.spi_cmd < 0) || (d.spi_cmd > 0xffff)) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	xref = TR_SPI_XREF(d.spi_bus, d.spi_cs.port, d.spi_cs.pin, d.spi_cmd);
	break;
    case TR_UDP:
    case TR_TCP:
	if (d.net_port > 0xffff) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	port = (uint32_t)d.net_port;
	if ((d.port_ref.len > 0) && (ep_param(st, &d.port_ref, &port) < 0))
	    return -1;
	// No address given is `udp <port>` / `tcp <port>`: take that port, any
	// peer. That is the only form an `in` buffer needs; an `out` without a
	// destination is caught at setup, where the direction is known.
	xref = (uint32_t)d.net_ip;
	break;
    case TR_UART:
	// 4 bits of unit and 28 of baud. A baud that does not fit is a typo,
	// not a rate: 268 Mbaud is past anything a part here can clock.
	if ((d.uart_unit > 15) || (d.uart_baud < 0) ||
	    (d.uart_baud > 0x0fffffff)) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	xref = TR_UART_XREF(d.uart_unit, d.uart_baud);
	break;
    case TR_SMS: {
	// The NUMBERS live in a string #param, named here: a list that can be
	// patched with `>` and kept by /save, so a node in the field gains or
	// loses a phone without a reflash. Resolved now, while the text is here
	// to name in the error.
	index_t ox = csp_lookup_decl(st, &d.sms_owner);
	int ot;
	if (ox == BAD_INDEX) {
	    csp_set_error(st, ERR_SMS_OWNERS);
	    return -1;
	}
	ot = decl(st, INDEX(ox), type);
	if (((ot != DECL_VARIABLE) && (ot != DECL_CONSTANT)) ||
	    (CSP_MASK(decl(st, INDEX(ox), vt), TYPE_BITS) != V_STRING)) {
	    csp_set_error(st, ERR_SMS_OWNERS);
	    return -1;
	}
	// The SIM PIN, if the card has one: a string #param too, so it belongs
	// to the node -- set there and kept by /save -- and never to the build.
	if (d.sms_pin.len > 0) {
	    index_t px = csp_lookup_decl(st, &d.sms_pin);
	    if ((px == BAD_INDEX) ||
		(((ot = decl(st, INDEX(px), type)) != DECL_VARIABLE) &&
		 (ot != DECL_CONSTANT)) ||
		(CSP_MASK(decl(st, INDEX(px), vt), TYPE_BITS) != V_STRING)) {
		csp_set_error(st, ERR_SMS_OWNERS);
		return -1;
	    }
	    xref = TR_SMS_XREF(ox, px);
	}
	else
	    xref = (uint32_t)ox;
	break;
    }
    case TR_ONEWIRE: {
	// Which device is a string #param: its ROM id belongs to the NODE, set
	// there and kept by /save, so one program serves every node.
	index_t rx = csp_lookup_decl(st, &d.ow_rom);
	int rt;
	if ((d.ow_pin.port > 15) || (d.ow_pin.pin > 255)) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	if (rx == BAD_INDEX) {
	    csp_set_error(st, ERR_ONEWIRE_ROM);
	    return -1;
	}
	rt = decl(st, INDEX(rx), type);
	if (((rt != DECL_VARIABLE) && (rt != DECL_CONSTANT)) ||
	    (CSP_MASK(decl(st, INDEX(rx), vt), TYPE_BITS) != V_STRING)) {
	    csp_set_error(st, ERR_ONEWIRE_ROM);
	    return -1;
	}
	ow_rom_ix = rx;
	xref = TR_OW_XREF(d.ow_pin.port, d.ow_pin.pin);
	break;
    }
    default:
	xref = 0;
	break;
    }

    if ((ix = csp_new_udecl(st, &d.name, DECL_BUFFER)) == BAD_INDEX)
	return -1;
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, d.opts.vt);
	    csp_decl_set_dir(dp_, d.opts.dir);
	    csp_decl_set_bf_nbytes(dp_, nbytes);
	    csp_decl_set_bf_transport(dp_, transport);
    }
    if (transport == TR_ONEWIRE) {
	// TWO constants, side by side: the pin, then the #param holding the ROM
	// id. Adjacent for the same reason as the UDP pair below, and checked
	// for the same reason.
	index_t ca, cr;
	if ((ca = new_signed_const(st, (ivalue_t)xref)) == BAD_INDEX)
	    return -1;
	if ((cr = new_signed_const(st, (ivalue_t)ow_rom_ix)) == BAD_INDEX)
	    return -1;
	if (cr != (index_t)(ca + 1)) {
	    csp_set_error(st, ERR_TOO_MANY_DECLARATIONS);
	    return -1;
	}
	csp_decl_set_bf_id(ram_decl_at(st,i), ca);
    }
    else if ((transport == TR_UDP) || (transport == TR_TCP)) {
	// TWO constants, made side by side: `id` is the address and `id + 1`
	// the port. new_signed_const always appends, so a pair made with
	// nothing in between is adjacent -- but that is an assumption about
	// another module, so it is CHECKED rather than trusted. A future
	// allocation slipped between these two would otherwise send every
	// datagram to whatever constant happened to land there.
	index_t ca, cp;
	if ((ca = new_signed_const(st, (ivalue_t)xref)) == BAD_INDEX)
	    return -1;
	if ((cp = new_signed_const(st, (ivalue_t)port)) == BAD_INDEX)
	    return -1;
	if (cp != (index_t)(ca + 1)) {
	    csp_set_error(st, ERR_TOO_MANY_DECLARATIONS);
	    return -1;
	}
	csp_decl_set_bf_id(ram_decl_at(st,i), ca);
    }
    else if (transport != TR_NONE) {
	value_t ep;
	index_t cx;
	ep.i = (ivalue_t)xref;
	if ((cx = lookup_const(st, V_INTEGER, ep)) == BAD_INDEX)
	    cx = new_signed_const(st, ep.i);
	csp_decl_set_bf_id(ram_decl_at(st,i), cx);
    }
    return 0;
}

//
// lookup lhs in assignement
// var =  oix '.' fld
//      | obj '.' fld
//      | fld
//      | <var> '[' <pos> ']'             // one bit
//      | <var> '[' <pos0> .. <pos1> ']'  // start pos / end pos
//
// FIXME: add part 
//      <var> '.' <part>   part = 'port'|'pin'|'period'...
//
NOINLINE static xindex_t lookup_field(csp_rt_t* st, index_t oix,
				      const tstr_t* name);

NOINLINE xindex_t lookup_lhs(csp_rt_t* st, const token_t* tv,
			     index_t oix, const pexpr_t* lhs)
{
    xindex_t ix;
    const tstr_t* name;

    if (oix == BAD_INDEX) {
	if (lhs->len == 1) {  // global | module local
	    name = &tv[lhs->pos].v.str;
	    ix = csp_lookup_decl(st,name);
	    // A #local's declaration carries no name (it lives in the define
	    // buffer until #end), so the lookup above cannot find one. This is
	    // the path csp_parse_local itself takes when it compiles the formula
	    // as `<name> = <expr>`.
	    if (ix == BAD_INDEX) {
		index_t lx = def_lookup_local(st, name);
		if (lx != BAD_INDEX)
		    ix = MAKE_INDEX(0, lx);
	    }
	    // Say WHICH name. Returning BAD_INDEX silently left ps.err at ERR_OK,
	    // and the caller's `return -1` then reported the error text for
	    // ERR_OK -- so an undeclared name on the left of a rule printed
	    // `ok`, which points nowhere. Every other exit from this function
	    // already names its reason.
	    if (ix == BAD_INDEX) {
		if (csp_set_error(st, ERR_VARIABLE_NOT_DECLARED))
		    csp_set_err_arg_tstr(st, 0, name);
		return BAD_INDEX;
	    }
	    // Only a member of THIS module is per-instance; a global resolved
	    // from inside the body stays global.
	    if (is_module_local(st, ix))
		ix = MAKE_XINDEX(XOBJ_CURRENT, XIDX(ix));
	}
	else if (lhs->len == 3) {  // obj.field
	    name = &tv[lhs->pos].v.str;
	    if (((oix = csp_lookup_decl(st,name)) == BAD_INDEX) ||
		(decl(st,INDEX(oix),type) != DECL_OBJECT)) {
		if (csp_set_error(st, ERR_OBJECT_NOT_DECLARED)) {
		    csp_set_err_arg_tstr(st, 0, name);
		}
		return BAD_INDEX;
	    }
	    name = &tv[lhs->pos+2].v.str;
	    goto field;
	}
	else if ((lhs->len >= 4) && (tv[lhs->pos+1].t == LB)) {
	    // Buf[pos] / Buf[pos0..pos1] -- byte access on a buffer
	    int j = lhs->pos;
	    int k;
	    ivalue_t p0, p1;
	    name = &tv[j].v.str;
	    if ((ix = csp_lookup_decl(st, name)) == BAD_INDEX) {
		if (csp_set_error(st, ERR_VARIABLE_NOT_DECLARED))
		    csp_set_err_arg_tstr(st, 0, name);
		return BAD_INDEX;
	    }
	    if (decl(st,INDEX(ix),type) != DECL_BUFFER) {
		csp_set_error(st, ERR_SYNTAX);
		return BAD_INDEX;
	    }
	    if ((k = buf_subscript(st, tv, j+2, lhs->pos + lhs->len, &p0)) < 0)
		return BAD_INDEX;
	    p1 = p0;
	    if ((tv[k].t == DOTDOT) &&
		((k = buf_subscript(st, tv, k+1, lhs->pos + lhs->len, &p1)) < 0))
		return BAD_INDEX;
	    return make_buf_view(st, ix, p0*8, (p1+1)*8-1);
	}
	else {
	    csp_set_error(st, ERR_SYNTAX);
	    return BAD_INDEX;
	}
    }
    else if (lhs->len == 1) {  // oix. <field>
	name = &tv[lhs->pos].v.str;
	goto field;
    }
    else {
	csp_set_error(st, ERR_SYNTAX);
	return BAD_INDEX;
    }
    return ix;
field:
    return lookup_field(st, oix, name);
}

// A named object's member: the object oix (its declaration) and the member's
// name -> the member as that object's xindex.
NOINLINE static xindex_t lookup_field(csp_rt_t* st, index_t oix,
				      const tstr_t* name)
{
    index_t mx = decl(st, INDEX(oix), mq_mx);  // module def
    ivalue_t dn = decl(st, INDEX(mx), md_n);    // number of elements
    index_t jx;

    if ((jx = lookup_decl_in(st, name,
			     INDEX(mx)+1,INDEX(mx)+1+dn))==BAD_INDEX) {
	if (csp_set_error(st, ERR_FIELD_NOT_FOUND)) {
	    csp_set_err_arg_tstr(st, 0, name);
	}
	return BAD_INDEX;
    }
    return MAKE_XINDEX(decl(st, INDEX(oix), mq_m), XIDX(jx));  // named object
}



//  part (',' part)* [? cond]
//
//     lhs   op   rhs    ? cond
//  -------------------------
//  print(x)             ? x > 10
//  obj.x    =  10       ? (y > z)
//  x        <- y+z      ? (y < z)
//  x = 1, y = 2         ? (y < z)
//  print(x)            [? true]
//
NOINLINE int asm_rule(csp_rt_t* st, const token_t* tv, size_t n,
		      index_t oix, const rule_body_part_t* part, int np,
		      const pexpr_t* cond)
{
    size_t num;
    int j, k;
    int dst = -1;
    int cnd = -1;
    int cnd2 = -1;

#ifdef DEBUG
    DBG("asm_rule\n");
    DBG("oix = %d\n", oix);
    DBG("np=%d\n", np);
    for (k = 0; k < np; k++) {
	DBG("part[%d]: assign=%d, rhs.len=%d, rhs.pos=%d\n", k,
	    part[k].assign, part[k].rhs.len, part[k].rhs.pos);
    }
    if (cond)
	DBG("cond.len=%d, cond.pos=%d\n", cond->len, cond->pos);
#endif
    // No per-rule State test is emitted anymore. A State-scoped rule (#in /
    // NORMAL+) is gated OUTSIDE its body: sequentially by the OP_INSTATE/NINSTATE
    // block gate (and, for a bare NORMAL+ rule, an OP_RULE.implicit check in
    // csp_eval_rule), and reactively at dispatch by rule_state[ord] (csp_react).
    // csp_csr gives each such rule a State dependency edge from rule_state, so a
    // State change still wakes it -- no folded "secret" EQI in the condition.
    // cnd stays -1 here (no State condition); the changed/user condition follows.

    // dry run (get nvar) union over all <- parts
    st->cs->nvar = 0;
    for (k = 0; k < np; k++) {
	if (part[k].assign == RIMP) {
	    int r;
	    num = part[k].rhs.len;
	    st->cs->rimp = 1;
	    r = csp_parse_const_expr(st, &tv[part[k].rhs.pos], &num, NULL);
	    st->cs->rimp = 0;
	    if (r == 0)
		return -1;
	}
    }
    if (st->cs->nvar) {
	cnd2 = alloc_reg(st);
	if (!asm_LI(st, cnd2, 0))
	    return -1;
	for (k = 0; k < st->cs->nvar; k++) {
	    if (!asm_mem(st, OP_CHG, cnd2, st->cs->var[k]))
		return -1;
	}
    }
    // cnd = state condition
    // cnd2 = changed condition
    if ((cnd >= 0) && (cnd2 >= 0)) {
	if (!asm_AND(st, cnd, cnd, cnd2))
	    return -1;
	free_reg(st, cnd2);
    }
    else if (cnd2 >= 0)
	cnd = cnd2;

    if (cond && ((num = cond->len) > 0)) {
	rentry_t rcond;
	// generate condition
	if (!csp_parse_expr(st, &tv[cond->pos], &num, &rcond))
	    return -1;
	if (!rcond.L) csp_load(st, &rcond);
	if (cnd < 0) {
	    cnd = alloc_reg(st);
	    if (!asm_MOV(st, cnd, rcond.reg))
		return -1;
	}
	else {
	    if (!asm_AND(st, cnd, rcond.reg, cnd))
		return -1;
	}
	free_reg(st, rcond.reg);
    }
    if (cnd < 0) {
	// No guard: always. -1 and not CSP_TRUE, so the listing can tell it from
	// a guard that folded to true (csp_expr.c, csp_list.erl).
	cnd = alloc_reg(st);
	if (!asm_LI(st, cnd, -1))
	    return -1;
    }
    if (!asm_RULE(st, &j, cnd, 0))
	return -1;
    free_reg(st, cnd);
    for (k = 0; k < np; k++) {
	rentry_t rbody;
	xindex_t ix = BAD_INDEX;   // may still name an object
	csp_part_t lpart = PART_VAL;
	pexpr_t lhs;
	// A[<expr>] target: the index register and the array's length, held from
	// where the subscript is compiled to just before the STORE. Arming any
	// earlier would be consumed by the RIGHT side's own load -- every mem
	// instruction goes through asm_seto, and the one-shot belongs to the
	// store. alen_a == 0 means this part has no runtime subscript.
	int      aidx = -1;
	uint16_t alen_a = 0;

	if (part[k].is_unpack) {          // <var> = <buffer>[bits]   (unpack)
	    xindex_t lx = csp_lookup_decl(st, &part[k].obj);
	    if (lx == BAD_INDEX) {
		csp_set_error(st, ERR_SYNTAX);
		return -1;
	    }
	    if ((XOBJ(lx) == XOBJ_GLOBAL) && is_module_local(st, lx))
		lx = MAKE_XINDEX(XOBJ_CURRENT, XIDX(lx));
	    if (dst >= 0) { free_reg(st, dst); dst = -1; }
	    memset(&rbody, 0, sizeof(rbody));
	    rbody.ix = part[k].src_view;  // load from the source sub-view
	    rbody.X  = 1;
	    rbody.vt = decl(st,INDEX(part[k].src_view),vt);
	    if (!coerce_assign(st, lx, &rbody))
		return -1;
	    if (!rbody.L)
		csp_load(st, &rbody);
	    dst = rbody.reg;
	    if (!asm_mem(st, OP_ST, dst, lx))
		return -1;
	    continue;
	}

	if ((num = part[k].rhs.len) == 0)
	    continue;
	if (dst >= 0) {  // only last part value is kept (for NEXT)
	    free_reg(st, dst);
	    dst = -1;
	}
	if (!csp_parse_expr(st, &tv[part[k].rhs.pos], &num, &rbody))
	    return -1;
	// lhs tokens directly precede the assign token
	lhs.pos = 0;
	lhs.len = 0;
	if (part[k].assign != 0) {
	    if (part[k].has_idx) {            // <buf> '[' i0 ['..' i1] ']' op <rhs>
		index_t bx = csp_lookup_decl(st, &part[k].obj);
		ivalue_t lo, hi;
		decl_t bt = (bx==BAD_INDEX)?DECL_NONE:decl(st,INDEX(bx),type);

		// `a.V[k] = rhs`: an array of the named object a. Its element
		// is a.V's declaration + k, folded like `V[k]` below; a runtime
		// k would need OP_SETO and OP_SETOX on one access.
		if ((bt == DECL_OBJECT) && (part[k].fld.len > 0) &&
		    (part[k].pfld.len == 0) && !part[k].idx_bits &&
		    !part[k].has_range) {
		    xindex_t fx = lookup_field(st, bx, &part[k].fld);
		    if (fx == BAD_INDEX)
			return -1;
		    if (!is_subscriptable(decl(st, XIDX(fx), type)) ||
			(part[k].idxe.len > 0)) {
			csp_set_error(st, ERR_SYNTAX);
			return -1;
		    }
		    if ((part[k].idx0 < 0) ||
			(part[k].idx0 >= (ivalue_t)csp_array_len(st, XIDX(fx)))) {
			csp_set_error(st, ERR_INDEX_RANGE);
			return -1;
		    }
		    ix = MAKE_XINDEX(XOBJ(fx), XIDX(fx) + (index_t)part[k].idx0);
		    if (!coerce_assign(st, ix, &rbody))
			return -1;
		    goto have_lhs;
		}

		// `A[k] = rhs` on an ARRAY. The LEFT side of a rule body is
		// matched by pat_body, not by the expression parser, so a
		// subscript arrives here as idx0 instead of going through the
		// primary that handles it on the read side. A constant index
		// folds to the element's own declaration: no SETOX, and the
		// bounds check lands at compile time.
		if ((bx != BAD_INDEX) && is_subscriptable(bt) &&
		    !part[k].idx_bits && !part[k].has_range &&
		    (csp_array_len(st, INDEX(bx)) > 1)) {
		    ivalue_t alen = (ivalue_t)csp_array_len(st, INDEX(bx));

		    ix = bx;
		    if ((XOBJ(ix) == XOBJ_GLOBAL) && is_module_local(st, ix))
			ix = MAKE_XINDEX(XOBJ_CURRENT, XIDX(ix));

		    if (part[k].idxe.len > 0) {   // A[<expr>] -- runtime index
			rentry_t rix;
			size_t   nix = part[k].idxe.len;
			if (!csp_parse_expr(st, &tv[part[k].idxe.pos], &nix, &rix))
			    return -1;
			if (csp_load(st, &rix) < 0)
			    return -1;
			aidx = rix.reg;
			alen_a = (uint16_t)alen;
		    }
		    else {                        // A[<const>] -- fold to the element
			if ((part[k].idx0 < 0) || (part[k].idx0 >= alen)) {
			    csp_set_error(st, ERR_INDEX_RANGE);
			    return -1;
			}
			ix = MAKE_XINDEX(XOBJ(ix),
					 XIDX(ix) + (index_t)part[k].idx0);
		    }
		    if (!coerce_assign(st, ix, &rbody))
			return -1;
		    goto have_lhs;
		}

		// byte access targets a buffer; pack (idx_bits) also a variable
		if ((bx == BAD_INDEX) || ((bt != DECL_BUFFER) &&
		    !(part[k].idx_bits && (bt == DECL_VARIABLE)))) {
		    csp_set_error(st, ERR_SYNTAX);
		    return -1;
		}
		// `Frame[BytePos] = rhs`: a runtime byte. The store is to the
		// byte at position 0 and an OP_SETOX in bits mode moves it --
		// armed below, after the right side is loaded, like an array's.
		if (!part[k].idx_bits && !part[k].has_range &&
		    (part[k].idxe.len > 0)) {
		    rentry_t rix;
		    size_t   nix = part[k].idxe.len;
		    if ((ix = make_buf_view(st, bx, 0, 7)) == BAD_INDEX)
			return -1;
		    if (!csp_parse_expr(st, &tv[part[k].idxe.pos], &nix, &rix))
			return -1;
		    if (csp_load(st, &rix) < 0)
			return -1;
		    aidx = rix.reg;
		    alen_a = subscript_len(st, XIDX(ix));
		    if (!coerce_assign(st, ix, &rbody))
			return -1;
		    goto have_lhs;
		}
		if (part[k].idx_bits) {       // already bit positions
		    lo = part[k].idx0;
		    hi = part[k].idx1;
		}
		else {                        // byte index -> bit range
		    ivalue_t p0 = part[k].idx0;
		    ivalue_t p1 = part[k].has_range ? part[k].idx1 : p0;
		    lo = p0*8;
		    hi = (p1+1)*8-1;
		}
		if ((ix = make_buf_view(st, bx, lo, hi)) == BAD_INDEX)
		    return -1;
		if (!coerce_assign(st, ix, &rbody))
		    return -1;
	    }
	    else if (part[k].pfld.len > 0) {  // <obj> '.' <fld> '.' <part>
		csp_part_t pt = part_from_tstr(&part[k].pfld);
		pexpr_t of;
		if (pt == PART_LAST) {
		    csp_set_error(st, ERR_SYNTAX);
		    return -1;
		}
		of.pos = part[k].rhs.pos - 6;  // <obj> '.' <fld>
		of.len = 3;
		if ((ix = lookup_lhs(st, tv, oix, &of)) == BAD_INDEX)
		    return -1;
		lpart = pt;
	    }
	    else if (part[k].fld.len > 0) {   // <obj> '.' <fld>  (field or part)
		csp_part_t pt = part_from_tstr(&part[k].fld);
		index_t ox2 = csp_lookup_decl(st, &part[k].obj);
		int is_obj = (ox2 != BAD_INDEX) &&
		    (decl(st,INDEX(ox2),type) == DECL_OBJECT);
		if (!is_obj && (pt != PART_LAST)) { // <var|field> '.' <part>
		    if (oix != BAD_INDEX) {   // object-init: obj is a field
			pexpr_t f;
			f.pos = part[k].rhs.pos - 4;
			f.len = 1;
			if ((ix = lookup_lhs(st, tv, oix, &f)) == BAD_INDEX)
			    return -1;
		    }
		    else {                    // global | module-local var
			ix = ox2;
			if (ix == BAD_INDEX) {
			    if (csp_set_error(st, ERR_VARIABLE_NOT_DECLARED))
				csp_set_err_arg_tstr(st, 0, &part[k].obj);
			    return -1;
			}
			if ((XOBJ(ix) == XOBJ_GLOBAL) && is_module_local(st, ix))
			    ix = MAKE_XINDEX(XOBJ_CURRENT, XIDX(ix));
		    }
		    lpart = pt;
		}
		else {                        // <obj> '.' <fld> op <rhs>
		    lhs.pos = part[k].rhs.pos - 4;
		    lhs.len = 3;
		}
	    }
	    else if (part[k].obj.len > 0) {   // <var> op <rhs>
		lhs.pos = part[k].rhs.pos - 2;
		lhs.len = 1;
	    }
	}
	if (lhs.len > 0) {
	    if ((ix = lookup_lhs(st, tv, oix, &lhs)) == BAD_INDEX)
		return -1;
	    if (!coerce_assign(st, ix, &rbody))
		return -1;
	}
    have_lhs:
	// <var> = <small-int-imm>  (plain value, not reactive) -> single STI,
	// mirroring EQI so the rule lists cleanly (State=OFF, not State=3). dst is
	// a dead register: STI never writes it, but NEXT points at it so the body
	// renders as the assignment.
	if ((ix != BAD_INDEX) && (lpart == PART_VAL) && !rbody.L &&
	    fits_sti((part[k].assign == RIMP) ? OP_STIMP : OP_ST, &rbody)) {
	    dst = alloc_reg(st);
	    if (alen_a) {
		arm_subscript(st, (reg_t)aidx, ix);
	    }
	    if (!asm_STI(st, dst, ix, (int8_t)rbody.val.i))
		return -1;
	    if (alen_a)
		free_reg(st, aidx);
	    continue;
	}
	if (!rbody.L)
	    csp_load(st, &rbody);
	dst = rbody.reg;
	if (ix != BAD_INDEX) {
	    if (lpart != PART_VAL) {      // <var> '.' <part> op <rhs>  -> STP
		if (!asm_mem_part(st, OP_STP, dst, ix, lpart))
		    return -1;
	    }
	    else {
		opcode_t op = (part[k].assign == RIMP) ? OP_STIMP : OP_ST;
		// Armed HERE, after the right side has been loaded: its own LD
		// would otherwise consume the one-shot meant for this store.
		if (alen_a) {
		    arm_subscript(st, (reg_t)aidx, ix);
		}
		if (!asm_mem(st, op, dst, ix))
		    return -1;
		if (alen_a)
		    free_reg(st, aidx);
	    }
	}
    }
    if (dst < 0) { // no body value, load TRUE
	dst = alloc_reg(st);
	if (!asm_LI(st, dst, 0))
	    return -1;
    }
    csp_instr_set_r_nxt(ram_instr_at(st,j), st->ps.nn - j);  // relative offset
    if (!asm_NEXT(st, dst))
	return -1;
    free_reg(st, dst);
    return 0;
}



// Emit an always-true rule "state_ix = snum" (RULE/body/NEXT shape, like
// asm_rule). Used for the object-init INIT auto-transition to NORMAL.
NOINLINE static int asm_state_set(csp_rt_t* st, xindex_t state_ix, int snum)
{
    reg_t cnd, dst;
    int rpos;

    cnd = alloc_reg(st);
    if (!asm_LI(st, cnd, -1))            // always-true condition
	return -1;
    if (!asm_RULE(st, &rpos, cnd, 0))
	return -1;
    free_reg(st, cnd);
    dst = alloc_reg(st);                 // dead reg for NEXT's body value
    if (!asm_STI(st, dst, state_ix, snum))
	return -1;
    csp_instr_set_r_nxt(ram_instr_at(st, rpos), st->ps.nn - rpos);  // skip body when false
    if (!asm_NEXT(st, dst))
	return -1;
    free_reg(st, dst);
    return 0;
}

// A #local ... in: a NAMED local -- a formula #local has no name -- marked in.
static int is_local_in(csp_rt_t* st, index_t jx)
{
    return (decl(st, jx, type) == DECL_VARIABLE) && decl(st, jx, local) &&
	(decl(st, jx, dir) & DIR_IN) && (decl(st, jx, name) != 0);
}

// The member of module mx called `name' when it is a #local ... in, else
// BAD_INDEX.
static index_t local_in_member(csp_rt_t* st, index_t mx, const tstr_t* name)
{
    index_t dn = decl(st, INDEX(mx), md_n);
    index_t jx = lookup_decl_in(st, (tstr_t*)name, INDEX(mx) + 1,
				INDEX(mx) + 1 + dn);
    if ((jx == BAD_INDEX) || !is_local_in(st, INDEX(jx)))
	return BAD_INDEX;
    return INDEX(jx);
}

// '#' <ModName> <ObjName> (<field> ('='|'<-') <expr>)*
//
// A '<-' init becomes a standing rule; '=' and '.part =' inits run once,
// gated on the object's State == INIT.
NOINLINE int csp_parse_object(csp_rt_t* st, const token_t* tv, size_t n,
			      const csp_stmt_t* sm)
{
    struct {
	tstr_t mod_name, obj_name;
	rule_body_part_t inits[MAX_INITS + 1];   // and an empty one to end
    } d;
    index_t mx, ix;
    int m, k, ni;

    d.mod_name = tv[SM_A(sm, 0)].v.str;
    d.obj_name = tv[SM_A(sm, 1)].v.str;
    if ((ni = stmt_parts(st, tv, sm, d.inits, MAX_INITS)) < 0)
	return -1;
    memset(&d.inits[ni], 0, sizeof(d.inits[ni]));
    for (k = 0; k < ni; k++)
	if (d.inits[k].assign == 0) {  // an init names what it sets
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}

    // Lookup module (global)
    if ((mx = lookup_decl_in(st, &d.mod_name, 0, st->ps.nd)) == BAD_INDEX) {
	if (csp_set_error(st, ERR_MODULE_NOT_DECLARED)) {
	    csp_set_err_arg_tstr(st, 0, &d.mod_name);
	}
	return -1;
    }
    if (decl(st,INDEX(mx),type) != DECL_MODULE) {
	if (csp_set_error(st, ERR_NOT_A_MODULE)) {
	    csp_set_err_arg_tstr(st, 0, &d.mod_name);
	}
	return -1;
    }
    if (st->ps.nq >= MAX_OBJECT_NUM) {
	csp_set_error(st, ERR_TOO_MANY_OBJECTS);
	return -1;
    }
    if ((ix = csp_new_udecl(st, &d.obj_name, DECL_OBJECT)) == BAD_INDEX)
	return -1;

    // Set up object slot. The DECLARATION carries the object number (mq.m); that
    // is the durable record. object[] is a reverse-map cache that csp_rt_start
    // rebuilds, and it does not exist yet -- it is laid out with the other
    // derived tables, which happens after parsing. csp_object_decl covers the
    // gap for anything that runs in between (listing while /pause defers the
    // rebuild).
    csp_decl_set_mq_mx(ram_decl_at(st, INDEX(ix)), mx);
    m = st->ps.nq + 1;
    csp_decl_set_mq_m(ram_decl_at(st, INDEX(ix)), m);
    st->ps.nq++;

    DBG("object %.*s.%.*s\n", DNAME(st, mx), DNAME(st, ix));    

    // Generate code for the init list. Two kinds:
    //  - reactive (<-) bindings become STANDING rules (must re-evaluate every
    //    cycle as their inputs change).
    //  - static (=, .part=) config/initial values run ONCE: gated on the
    //    object's State == INIT and terminated by State = NORMAL. Writing them
    //    every cycle is wasteful and, for config parts (OP_STP), keeps `anyd`
    //    set forever so the program never idles. The State = NORMAL is a default
    //    the module's own #in INIT may override within the same cycle (its write
    //    lands in DOUT after this one, and last-writer wins at commit).
    {
	// obj.State: State is always the module's first member (module decl + 1).
	xindex_t state_ix = MAKE_XINDEX(m, INDEX(mx) + 1);
	int nstatic = 0;
	int mk = -1;
	reg_t cnd;

	// Emit reactive (<-) bindings as standing rules; compact the static parts
	// to the front of d.inits[] (in place, order preserved) so they can go
	// into ONE grouped rule below.
	for (k = 0; (k < MAX_INITS) && (d.inits[k].obj.len > 0); k++) {
	    // A #local ... in: its formula, as a plain rule every cycle -- no
	    // change gate, no INIT gate -- in front of the OP_NEW below, so the
	    // instance body sees this cycle's value. `=` and `<-` alike: both
	    // say "this is what X is". local_def lets the one assignment
	    // through coerce_assign, as csp_parse_local does for its formula.
	    index_t lx = (d.inits[k].fld.len == 0) ? local_in_member(st, mx,
						     &d.inits[k].obj) : BAD_INDEX;
	    if (lx != BAD_INDEX) {
		rule_body_part_t p = d.inits[k];
		int r;
		p.assign = EQ;
		st->cs->local_def = (index_t)(INDEX(lx) + 1);
		r = asm_rule(st, tv, n, ix, &p, 1, NULL);
		st->cs->local_def = 0;
		if (r < 0)
		    return -1;
	    }
	    else if (d.inits[k].assign == RIMP) {     // reactive: standing rule
		rule_body_part_t p = d.inits[k];
		if (asm_rule(st, tv, n, ix, &p, 1, NULL) < 0)
		    return -1;
	    }
	    else {
		if (nstatic != k)
		    d.inits[nstatic] = d.inits[k];
		nstatic++;
	    }
	}

	// A #local ... in this instance leaves unbound is bound to its default
	// -- written where a binding would be, so the body reads it the same way
	// -- and one without a default is an error.
	{
	    index_t dn = decl(st, INDEX(mx), md_n);
	    index_t jx;
	    for (jx = INDEX(mx) + 1; jx <= INDEX(mx) + dn; jx++) {
		int bound = 0;
		reg_t c, r;
		int rpos;
		if (!is_local_in(st, jx))
		    continue;
		for (k = 0; (k < MAX_INITS) && (d.inits[k].obj.len > 0); k++)
		    if ((d.inits[k].fld.len == 0) &&
			(local_in_member(st, mx, &d.inits[k].obj) == jx))
			bound = 1;
		if (bound)
		    continue;
		if (decl(st, jx, dir) != DIR_INOUT) {     // no default: say so
		    if (csp_set_error(st, ERR_LOCAL_IN_UNBOUND)) {
			csp_set_err_arg_ix(st, 0, jx);
			csp_set_err_arg_ix(st, 1, jx);
		    }
		    return -1;
		}
		c = alloc_reg(st);
		if (!asm_LI(st, c, -1) || !asm_RULE(st, &rpos, c, 0))
		    return -1;
		free_reg(st, c);
		r = alloc_reg(st);
		if (!csp_load_int(st, r, decl(st, jx, va_init).i) ||
		    !asm_mem(st, OP_ST, r, MAKE_XINDEX(m, jx)))
		    return -1;
		csp_instr_set_r_nxt(ram_instr_at(st, rpos), st->ps.nn - rpos);
		if (!asm_NEXT(st, r))
		    return -1;
		free_reg(st, r);
	    }
	}

	if (nstatic > 0) {
	    cnd = alloc_reg(st);
	    if (!asm_mem(st, OP_LD, cnd, state_ix))   // load obj.State
		return -1;
	    if (!asm_INSTATE(st, &mk, cnd, 0, 0))     // gate on INIT (snum 0)
		return -1;
	    free_reg(st, cnd);
	    // all static config/init writes in ONE rule (shares one LI/RULE/NEXT)
	    if (asm_rule(st, tv, n, ix, d.inits, nstatic, NULL) < 0)
		return -1;
	    // auto-transition, AFTER the last static init: State = NORMAL (snum 1)
	    if (asm_state_set(st, state_ix, 1) < 0)
		return -1;
	    // patch the gate to skip the whole INIT block when State != INIT
	    csp_instr_set_in_nxt(ram_instr_at(st, mk), st->ps.nn - mk);
	}
    }
    return asm_NEW(st, decl(st, INDEX(mx), md_ent), ix);
}

// A bare top-level rule (no explicit #in, not inside a module) runs in the two
// built-in operating states INIT and NORMAL by default -- "NORMAL+". So global
// logic quiesces when the machine enters a SPECIAL state (FAILSAFE, REBOOT, or a
// user state) instead of leaking into it: FAILSAFE stays an island. INIT is
// included so a stateless program -- which sits in INIT forever, with no state
// machine to move it -- runs its rules from cycle 0 with no startup transition.
//
// Only the per-rule condition (State==INIT || State==NORMAL) is folded in (via
// sdefv, see asm_rule) -- NO OP_INSTATE block gate. A per-rule gate would put an
// INSTATE at each rule's reactive entry ip and break csp_react's dispatch; the
// condition alone gates both the sequential and reactive paths correctly. The
// listing suppresses this implicit State test (csp_print.c OP_EQI) so bare rules
// list back bare. Module-body rules keep their ENTER/LEAVE gating (sdef stays -1
// there). Returns 1 if a wrap was applied (caller must clear it after the rule).
//
// A #local's formula is not wrapped: it is a definition, not an action, and
// holds in every state -- a state machine's helpers (`#local GoUp = ...`) read
// the same in its own states as in NORMAL. It writes nothing but itself, so
// FAILSAFE stays an island all the same.
NOINLINE static int wrap_normal_plus(csp_cstate_t* cs)
{
    if ((cs->sdef >= 0) || (cs->mdef != BAD_INDEX) || cs->local_def ||
	cs->sim_base)
	return 0;                       // in #in, a module, a #local, a --sim: no wrap
    cs->sdefv[0] = STATE_INIT;
    cs->sdefv[1] = STATE_NORMAL;
    cs->n_sdef   = 2;
    cs->sdef     = STATE_INIT;          // >= 0 so asm_rule folds the OR condition
    cs->rule_implicit = 1;              // mark the OP_RULE for bare listing
    return 1;
}

NOINLINE int csp_parse_rule(csp_rt_t* st, const token_t* tv, size_t n,
			    const csp_stmt_t* sm)
{
    struct {
	pexpr_t cond;
	rule_body_part_t body[MAX_BODY_PARTS];
    } d;
    int np;
    int wrap;

    d.cond.pos = d.cond.len = 0;
    if ((np = stmt_parts(st, tv, sm, d.body, MAX_BODY_PARTS)) < 0)
	return -1;
    if (sm->act == A_rule_guarded) {
	d.cond.pos = SM_A(sm, 2);
	d.cond.len = SM_B(sm, 2) - SM_A(sm, 2);
	if (stmt_expr(st, tv, &d.cond) < 0)
	    return -1;
    }

    wrap = wrap_normal_plus(st->cs);
    if (asm_rule(st, tv, n, BAD_INDEX, d.body, np, &d.cond) < 0)
	return -1;
    if (wrap) {                         // clear the NORMAL+ context (no gate)
	st->cs->sdef   = -1;
	st->cs->n_sdef = 0;
	st->cs->rule_implicit = 0;
    }
    return 0;
}

// '<buffer>' '<<=' <field>... ['?' <cond>]   (frame packing)
//   <field> := <expr> [':' <bits>]   blank separated
// Fields are laid out at ascending bit offsets, each masked to its width.
// Sugar for a sequence of bit-field stores: <buf>[off..off+w-1] = <expr>.
struct pack_field { pexpr_t val; ivalue_t bits; };

NOINLINE int csp_parse_pack(csp_rt_t* st, const token_t* tv, size_t n,
			    const csp_stmt_t* sm)
{
    struct {
	tstr_t buffer;
	pexpr_t cond;
	struct pack_field field[MAX_PACK + 1];
    } d;
    rule_body_part_t part[MAX_PACK];
    index_t bx;
    int np = 0, off = 0;
    decl_t bt;
    int unpack;
    int j = SM_A(sm, 2), e = SM_B(sm, 2);

    memset(&d, 0, sizeof(d));
    // the buffer is a name
    if (SM_B(sm, 0) - SM_A(sm, 0) != 1) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    d.buffer = tv[SM_A(sm, 0)].v.str;
    // the fields, csp.y pack_list: `<int>', `<ref>' or `(<expr>)', each
    // with `:<bits>' or not
    while (j < e) {
	int f = j, depth = 0;

	if (np >= MAX_PACK) {
	    if (csp_set_error(st, ERR_TOO_MANY_PARTS))
		csp_set_err_arg_int(st, 0, MAX_PACK);
	    return -1;
	}
	if (tv[j].t == INT)
	    j++;
	else if (tv[j].t == LP) {
	    do {
		if (tv[j].t == LP) depth++;
		else if (tv[j].t == RP) depth--;
		j++;
	    } while (depth > 0);
	}
	else {                          // a ref: name(.name)*, [ ... ]
	    j++;
	    while ((j < e) && (tv[j].t == DOT))
		j += 2;
	    if ((j < e) && (tv[j].t == LB)) {
		do {
		    if (tv[j].t == LB) depth++;
		    else if (tv[j].t == RB) depth--;
		    j++;
		} while (depth > 0);
	    }
	}
	d.field[np].val.pos = f;
	d.field[np].val.len = j - f;
	if (stmt_expr(st, tv, &d.field[np].val) < 0)
	    return -1;
	if ((j < e) && (tv[j].t == COLON)) {
	    d.field[np].bits = tv[j + 1].v.val.i;
	    j += 2;
	}
	np++;
    }
    np = 0;
    if ((sm->act == A_pack_guarded) || (sm->act == A_unpack_guarded)) {
	d.cond.pos = SM_A(sm, 4);
	d.cond.len = SM_B(sm, 4) - SM_A(sm, 4);
	if (stmt_expr(st, tv, &d.cond) < 0)
	    return -1;
    }
    unpack = ((sm->act == A_unpack) || (sm->act == A_unpack_guarded));

    bx = csp_lookup_decl(st, &d.buffer);
    bt = (bx == BAD_INDEX) ? DECL_NONE : decl(st,INDEX(bx),type);
    if ((bt != DECL_BUFFER) && (bt != DECL_VARIABLE)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    while ((np < MAX_PACK) && (d.field[np].val.len > 0)) {
	struct pack_field* f = &d.field[np];
	int w = f->bits;
	index_t fx = BAD_INDEX;            // the field's variable, if a single name
	if ((f->val.len == 1) && (tv[f->val.pos].t == WORD))
	    fx = csp_lookup_decl(st, &tv[f->val.pos].v.str);
	if (w <= 0) {                      // default width: variable's resolution
	    if (fx == BAD_INDEX) {
		csp_set_error(st, ERR_SYNTAX);
		return -1;
	    }
	    w = GET_RES(decl(st,INDEX(fx),res));
	}
	memset(&part[np], 0, sizeof(part[np]));
	part[np].assign = EQ;
	if (unpack) {                      // <var> = <buffer>[off..off+w-1]
	    index_t vw;
	    if (fx == BAD_INDEX) {         // unpack target must be a variable
		csp_set_error(st, ERR_SYNTAX);
		return -1;
	    }
	    if ((vw = make_buf_view(st, bx, off, off + w - 1)) == BAD_INDEX)
		return -1;
	    part[np].obj       = tv[f->val.pos].v.str;
	    part[np].is_unpack = 1;
	    part[np].src_view  = vw;
	}
	else {                             // <buffer>[off..off+w-1] = <expr>
	    part[np].obj      = d.buffer;
	    part[np].has_idx  = 1;
	    part[np].idx_bits = 1;
	    part[np].idx0     = off;
	    part[np].idx1     = off + w - 1;
	    part[np].rhs      = f->val;
	}
	off += w;
	np++;
    }
    return asm_rule(st, tv, n, BAD_INDEX, part, np,
		    (d.cond.len > 0) ? &d.cond : NULL);
}

// create (or reuse) a synthetic HEAP sub-view into buffer `parent`, covering
// bits [b0 .. b1]. Used for Buf[pos]/Buf[pos0..pos1]. Parent decl index, start
// bit and length are stashed in the can fields and translated to a VIEW_HEAP
// entry in csp_rt_start (after the parent buffer has been allocated).
NOINLINE index_t make_buf_view(csp_rt_t* st, xindex_t parent,
			       ivalue_t b0, ivalue_t b1)
{
    index_t ix;
    int i;
    index_t pi = XIDX(parent);
    const tstr_t name = { .ptr = NULL, .len = 0 };

    // Both call sites hand us raw byte indices scaled to bits, so this is where
    // Buf[a..b] is bounds-checked: against the buffer, and against what ca.bit
    // and ca.len can hold. Otherwise the slice wrapped and read past the heap.
    if ((b0 < 0) || (b1 < b0) || (b0 > MAX_VIEW_BIT) ||
	((b1 - b0) + 1 > MAX_RES_BITS) ||
	(b1 >= (ivalue_t)decl(st, pi, bf_nbytes) * 8)) {
	csp_set_error(st, ERR_NUMBER_RANGE);
	return BAD_INDEX;
    }
    for (i = 0; i < st->ps.nd; i++) {  // dedup
	if ((csp_decl_get_type(ram_decl_at(st,i)) == DECL_VIEW) &&
	    (csp_decl_get_ca_id(ram_decl_at(st,i)) == pi) &&
	    (csp_decl_get_ca_bit(ram_decl_at(st,i)) == b0) &&
	    (csp_decl_get_ca_len(ram_decl_at(st,i)) == MAKE_FIELD_LEN((b1-b0)+1)))
	    return MAKE_INDEX(0, i);
    }
    if ((ix = csp_new_decl(st,&name,DECL_VIEW,0)) == BAD_INDEX)
	return BAD_INDEX;
    i = INDEX(ix);
    {
    	csp_decl_t* dp_ = ram_decl_at(st,i);
	    csp_decl_set_vt(dp_, V_UNSIGNED);
	    csp_decl_set_dir(dp_, decl(st,pi,dir));
	    csp_decl_set_res(dp_, MAKE_RES((b1-b0)+1));
	    csp_decl_set_ca_id(dp_, pi);
	    csp_decl_set_ca_bit(dp_, b0);
	    csp_decl_set_ca_len(dp_, MAKE_FIELD_LEN((b1-b0)+1));
	    csp_decl_set_ca_endian(dp_, E_NATIVE);
    }
    return ix;
}

// '#' ('disable'|'enable') <rule-range>
//   <rule-range> = <item> (WS <item>)*,  <item> = N | N '-' M
//
// Emits NO instructions: this edits the disable set, it is not part of the
// program. Numbers are stored as typed and only resolved to instruction
// addresses in build_dis_ip, so an edit that renumbers re-resolves on its own.
//
// A number past the last rule is an ERROR, not a note: naming a rule that does
// not exist is far more often a typo than intent. That does mean `#disable 5`
// cannot sit ABOVE the rules in a source file -- which is fine, since counting
// rules that come later is awkward and the line reads better after them.
//
// A RANGE is different: `1-40` on a six-rule program is a sweep, not a claim
// about rule 40, so the top end is clamped and only a range that starts past
// the end is rejected.
//
// The scanner has already turned "1-3" into INT MINUS INT, which is why this
// reads tokens rather than the raw text.
NOINLINE static int csp_parse_disable(csp_rt_t* st, token_t* tv, int ti,
				      size_t n, int off)
{
    int i = ti;
    int nr = (int)csp_n_rules(st);   // current, not the last rebuild's count
    int cap = (nr < MAX_DIS_RULES) ? nr : MAX_DIS_RULES;

    if ((int)n <= ti) {                       // bare "#disable": nothing to do
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    while ((i < (int)n) && (tv[i].t != NEWLINE)) {
	int lo, hi, k;
	if (tv[i].t != INT) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	lo = hi = (int)tv[i].v.val.i;
	i++;
	if ((i+1 < (int)n) && (tv[i].t == MINUS) && (tv[i+1].t == INT)) {
	    hi = (int)tv[i+1].v.val.i;
	    i += 2;
	}
	if ((lo < 1) || (hi < lo)) {
	    csp_set_error(st, ERR_BAD_RULE_RANGE);
	    csp_set_err_arg_int(st, 0, MAX_DIS_RULES);
	    return -1;
	}
	if (lo > cap) {              // the whole item is past the last rule
	    csp_set_error(st, ERR_NO_SUCH_RULE);
	    csp_set_err_arg_int(st, 0, lo);
	    csp_set_err_arg_int(st, 1, nr);
	    return -1;
	}
	if (hi > cap)
	    hi = cap;                // range overshoot: sweep to the end
	for (k = lo; k <= hi; k++) {
	    if (off) bitset_set(st->dis_rule, k-1);
	    else     bitset_clr(st->dis_rule, k-1);
	}
    }
    // Which rules are off is not the program: nothing was emitted, so the
    // layout stands and the next cycle only re-marks dis_ip. A rebuild here
    // re-laid the heap -- every value back to its initial one, the program
    // started over on a running node -- and without csp_setup, so a board's
    // outputs were left unset until /resume. Before the first layout, or with
    // an add still waiting for its rebuild, that rebuild re-derives it anyway.
    if (st->started && !st->edited)
	st->dis_stale = 1;
    else
	st->edited = 1;
    return 0;
}

// '>' command
// An immediate belongs to the REPL layer (csp_process_immediate), not here --
// it EVALUATES rather than compiles, and this file is the compiler.
//
// It used to `return 0`, which is "accepted": a `> name = value` reaching this
// path was silently discarded. Refusing is the honest answer; the file reader
// routes such a line to csp_process_line before it ever gets here, so this is
// now only reached by a path that has not been thought about.
NOINLINE int csp_parse_immediate(csp_rt_t* st, token_t* tv, int ti, size_t n)
{
    (void)tv; (void)ti; (void)n;
    csp_set_error(st, ERR_SYNTAX);
    return -1;
}


// Emit the block gate for `#in <states...>` (or the implicit NORMAL+ wrap). One
// LD of State, then an OR-chain: each state but the last is an OP_NINSTATE that
// jumps INTO the block when it matches; the last is an OP_INSTATE that skips the
// block when it does not. So the chain reads "enter if A, else enter if B, else
// enter if C, else skip." The NINSTATE targets (block start) are patched here;
// the INSTATE skip distance is patched at #end. Sets st->cs->sdefv/n_sdef/sdef (used
// by asm_rule to fold the reactive per-rule State condition) and st->cs->in_marker.
NOINLINE static bool_t open_in_block(csp_rt_t* st, const uint8_t* states, int ns,
				     int implicit)
{
    reg_t cnd;
    int npos[MAX_IN_STATES];
    int mk = 0, k, l1;

    if ((ns < 1) || (ns > MAX_IN_STATES))
	return 0;
    cnd = alloc_reg(st);
    if (!asm_mem(st, OP_LD, cnd, st->cs->sx))
	return 0;
    for (k = 0; k < ns - 1; k++)
	if (!asm_NINSTATE(st, &npos[k], cnd, states[k]))
	    return 0;
    if (!asm_INSTATE(st, &mk, cnd, states[ns-1], implicit))
	return 0;
    free_reg(st, cnd);
    l1 = st->ps.nn;                     // block starts right after the chain
    for (k = 0; k < ns - 1; k++)        // NINSTATE jumps forward into the block
	csp_instr_set_in_nxt(ram_instr_at(st, npos[k]), l1 - npos[k]);
    for (k = 0; k < ns; k++)
	st->cs->sdefv[k] = states[k];
    // PUSH BEFORE the new context is installed: what the pop restores is the
    // block around us, not this one.
    if (!blk_push(st, (index_t)mk, BLK_IN, st->ps.line))
	return 0;
    st->cs->n_sdef  = (uint8_t)ns;
    st->cs->sdef    = states[0];
    st->cs->in_marker = mk;
    return 1;
}

// Close the current #in block. The patch and the state restore are blk_pop's;
// this name is kept because asm_decl_init reads better with it.
NOINLINE static void close_in_block(csp_rt_t* st)
{
    blk_pop(st);
}

// '#' 'when' <expr>  ...  '#' 'end'
//
// A block gate on a CONDITION, where `#in <state>+` is one on the state machine.
// A SECOND WORD rather than a second meaning for `#in`: `#in Idle` reads as "in
// this state", and giving that word a second sense makes both harder to read.
//
// WHAT IT COMPILES TO:
//
//     <the condition, into a register>
//     NINSTATE r, 0, nxt        skip the block when the condition is false
//     <the rules>
//
// OP_NINSTATE already means "if reg == imm, jump nxt". With imm 0 and nxt
// patched past the block at `#end`, that is exactly "skip unless the condition
// holds" -- so NO NEW OPCODE and no ROM format change, and the same truthiness
// OP_RULE tests (nonzero, not == 1). That is the whole of Tony's hint about
// reusing `#in`: the gate was already there, it just needed a different imm.
//
// The condition is emitted as PLAIN INSTRUCTIONS, not as a rule of its own. One
// evaluation per cycle for the whole block, which is what a block is for:
// measured, `? Drdy.fired` costs one instruction per rule but
// `? Drdy.fired && A < 100` costs five.
NOINLINE int csp_parse_when(csp_rt_t* st, token_t* tv, int ti, size_t n)
{
    rentry_t rc;
    size_t num;
    int mk = 0;

    if ((ti >= (int)n) || (tv[ti].t == NEWLINE)) {
	csp_set_error(st, ERR_SYNTAX);     // a gate with no condition is nothing
	return -1;
    }
    // Blocks NEST -- a condition refining another one is the ordinary case -- and
    // #in and #when share the stack, so the only limit is its depth.
    if (st->cs->blk_depth >= CSP_MAX_BLOCK) {
	block_too_deep(st);
	return -1;
    }
    num = n - (size_t)ti;
    if (!csp_parse_expr(st, &tv[ti], &num, &rc))
	return -1;
    if (!rc.L)
	csp_load(st, &rc);
    if (!asm_NINSTATE(st, &mk, rc.reg, 0)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    free_reg(st, rc.reg);
    if (!blk_push(st, (index_t)mk, BLK_WHEN, st->ps.line)) {
	csp_set_error(st, ERR_END_MISMATCH);
	return -1;
    }
    st->cs->in_marker = (index_t)mk;
    return 0;
}

// '#' 'else'  -- inside a #when, the rules that run when its condition did not
// hold, up to the #end.
//
// The condition is NOT evaluated again. elapsed(T) and progress(T) read the
// clock, so a second evaluation can answer differently from the first and run
// both halves, or neither. Instead the then-part ends in a jump past the
// else-part, and the #when's gate is moved to skip into it:
//
//     <the condition>
//     NINSTATE r, 0, ->else     false: into the else-part
//     <the then-rules>
//     LI       t, 1             true, at the end of them: past the else-part,
//     INSTATE  t, 0, ->end      1 != 0 always skips
//   else:
//     <the else-rules>
//   end:
//
// NO NEW OPCODE and no ROM format change, as for #when. `LI ; INSTATE 0' is
// made by nothing else (an #in gate is `LD State ; ...INSTATE'), which is how
// the listings tell the #else back. The block stays open; #end closes it by
// patching the INSTATE, as it would the gate. #locals of the then-part end
// here, as they would at an #end.
NOINLINE int csp_parse_else(csp_rt_t* st, token_t* tv, int ti, size_t n)
{
    csp_block_t* b;
    reg_t t;
    int mk = 0;

    if ((ti < (int)n) && (tv[ti].t != NEWLINE)) {
	csp_set_error(st, ERR_SYNTAX);     // `#else when ...' is not (yet) a thing
	return -1;
    }
    if ((st->cs->blk_depth == 0) ||
	((b = &st->cs->blk[st->cs->blk_depth - 1])->kind != BLK_WHEN)) {
	csp_set_error(st, ERR_END_MISMATCH);   // no #when to be the other half of
	return -1;
    }
    t = alloc_reg(st);
    if (!asm_LI(st, t, 1) || !asm_INSTATE(st, &mk, t, 0, 0)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    free_reg(st, t);
    csp_instr_set_in_nxt(ram_instr_at(st, b->mark), st->ps.nn - b->mark);
    b->mark = (index_t)mk;
    b->kind = BLK_ELSE;
#if CSP_DEFINE_BYTES > 0
    st->def_used = b->def_mark;
#endif
    st->cs->in_marker = (index_t)mk;
    return 0;
}

// Close the current #when: patch the NINSTATE to jump past everything emitted
// since it. The mirror of close_in_block, and the same one-line patch.


// '#' 'import' <name> | <root> "<path>" | "<path>"
//
// Reads the line and leaves the request in cs->imp_*; it loads nothing. The
// caller of csp_parse runs csp_import_run once the line is done -- csp_parse is
// not re-entrant, and the file system is the port's (csp_rt.c/csp_compile.c
// never touch one). See utils/syntax.terms for what the three forms mean.
//
// At the top level only. An import inside a module would splice another file's
// declarations into it, which nobody means.
static int copy_name(csp_rt_t* st, char* dst, size_t max, const token_t* t)
{
    if ((size_t)t->v.str.len >= max) {
	csp_set_error(st, ERR_NAME_TOO_LONG);
	return -1;
    }
    memcpy(dst, t->v.str.ptr, t->v.str.len);
    dst[t->v.str.len] = '\0';
    return 0;
}

NOINLINE int csp_parse_import(csp_rt_t* st, token_t* tv, int ti, size_t n)
{
    int k = (int)n;
    while ((k > ti) && (tv[k-1].t == NEWLINE))
	k--;                                    // the tokens that say something
    if ((st->cs->blk_depth > 0) || (st->cs->mdef != BAD_INDEX)) {
	csp_set_error(st, ERR_IMPORT_WHERE);
	return -1;
    }
    if (!(((k - ti) == 1) && ((tv[ti].t == WORD) || (tv[ti].t == STR))) &&
	!(((k - ti) == 2) && (tv[ti].t == WORD) && (tv[ti+1].t == STR))) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
#if defined(CSP_HAVE_IMPORT)
    st->cs->imp_root[0] = '\0';
    st->cs->imp_quoted = (tv[k-1].t == STR);
    if (((k - ti) == 2) &&
	(copy_name(st, st->cs->imp_root, sizeof(st->cs->imp_root), &tv[ti]) < 0))
	return -1;
    if (copy_name(st, st->cs->imp_path, sizeof(st->cs->imp_path), &tv[k-1]) < 0)
	return -1;
    st->cs->imp_pending = 1;
    return 0;
#else
    csp_set_error(st, ERR_NO_IMPORT);
    return -1;
#endif
}

// #in <state> [<state> ...]  -- a block that runs in ANY of the listed states.
// Multiple states OR together (see open_in_block). A single state is the common
// case and emits exactly one OP_INSTATE, byte-identical to the pre-multi format.
NOINLINE int csp_parse_in(csp_rt_t* st, token_t* tv, int ti, size_t n)
{
    uint8_t states[MAX_IN_STATES];
    int ns = 0;
    int i;

    if (tv[ti].t != WORD) return -1;

    if (st->cs->blk_depth >= CSP_MAX_BLOCK) {
	block_too_deep(st);
	return -1;
    }
    for (i = ti; (i < (int)n) && (tv[i].t == WORD); i++) {
	int s;
	if (ns >= MAX_IN_STATES) {
	    if (csp_set_error(st, ERR_TOO_MANY_PARTS))
		csp_set_err_arg_int(st, 0, MAX_IN_STATES);
	    return -1;
	}
	if ((s = lookup_state(st, &tv[i].v.str)) < 0) {
	    csp_set_err_arg_tstr(st, 0, &tv[i].v.str);
	    csp_set_error(st, ERR_STATE_NOT_DECLARED);
	    return -1;
	}
	states[ns++] = (uint8_t)s;
    }
    if (!open_in_block(st, states, ns, 0)) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    return 0;
}

// no need to use pattern parser here, yet too simple
NOINLINE int csp_parse_states(csp_rt_t* st, token_t* tv, int ti, size_t n)
{
    // One cursor for the whole statement, so `#states a b c` packs into a
    // single block. Local on purpose -- see add_state for why it must not reach
    // back into a block an earlier line created.
    index_t blk = BAD_INDEX;
    int i;
    for (i = ti; i < n; i++) {
	int j;
	if (tv[i].t != WORD) return -1;
	if ((j = lookup_state(st, &tv[i].v.str)) >= 0)
	    continue; // already installed (no error maybe warning?)
	if (add_state(st, &tv[i].v.str, &blk) < 0)
	    return -1;
    }
    return 0;
}

// One statement, tv[0] .. tv[num-1]: the grammar, then what it is. 0, or -1
// with the error set.
NOINLINE static int parse_stmt(csp_rt_t* st, token_t* tv, size_t num)
{
    csp_stmt_t sm;
    int r = -1;

    if (tv[0].t == NEWLINE)
        r = 0;
    // The grammar first, utils/candyspeak.y: what it does not have is a syntax
    // error, before anything is declared. The parse functions rewrite tv,
    // so it cannot come after them.
    else if (csp_lr_line(tv, num, &sm) != 0) {
        csp_set_error(st, ERR_SYNTAX);
        r = -1;
    }
    // converted to the grammar's statement
    else if ((sm.act == A_digital) || (sm.act == A_digital_pins))
        r = csp_parse_digital(st, tv, &sm);
    else if ((sm.act == A_analog) || (sm.act == A_analog_pins))
        r = csp_parse_analog(st, tv, &sm);
    else if ((sm.act == A_variable) || (sm.act == A_variable_init))
        r = csp_parse_variable(st, tv, num, &sm);
    else if ((sm.act == A_local) || (sm.act == A_local_init))
        r = csp_parse_local(st, tv, num, &sm);
    else if (sm.act == A_constant)
        r = csp_parse_constant(st, tv, &sm);
    else if ((sm.act == A_param) || (sm.act == A_param_init))
        r = csp_parse_param(st, tv, &sm);
    else if ((sm.act == A_timer) || (sm.act == A_timer_init))
        r = csp_parse_timer(st, tv, num, &sm);
    else if (sm.act == A_field)
        r = csp_parse_field(st, tv, &sm);
    else if (sm.act == A_buffer)
        r = csp_parse_buffer(st, tv, &sm);
    else if (sm.act == A_module)
        r = csp_parse_module(st, tv, &sm);
    else if (sm.act == A_end)
        r = csp_parse_end(st);
    else if ((tv[0].t == HASH) && (tv[1].t == T_IN)) {
        r = csp_parse_in(st, tv, 2, num);
    }
    // #field needs no branch of its own: 'field' is not a reserved token, so
    // it arrives as a WORD and find_decl_entry maps it like every other
    // declaration keyword. ('can' still is reserved -- it is the transport
    // option on #buffer -- which is exactly why #field DID need one.)
    // Reserved tokens, so they never reach the WORD branch and
    // get mistaken for a module instantiation.
    else if ((tv[0].t == HASH) &&
    	 ((tv[1].t == T_DISABLE) || (tv[1].t == T_ENABLE))) {
        r = csp_parse_disable(st, tv, 2, num, (tv[1].t == T_DISABLE));
    }
    // #define is matched by hand, before find_decl_entry: it is not a token
    // and it makes NO declaration, so neither the token table nor decl_table
    // has a row for it. Same treatment as `bind`.
    else if ((tv[0].t == HASH) && (tv[1].t == WORD) &&
    	 (tv[1].v.str.len == 6) &&
    	 (ro_memcmp(ros_define, tv[1].v.str.ptr, 6) == 0)) {
        r = csp_parse_define(st, tv, 2, num);
    }
    else if ((tv[0].t == HASH) && (tv[1].t == WORD)) {
        int i = find_decl_entry(tv[1].v.str.ptr,tv[1].v.str.len);
        // `#variable out = 0`: `out` is a direction keyword, so the scanner
        // hands it over as a token and not a WORD -- pmatch's {str, name}
        // then simply does not match and the whole line reports "syntax
        // error", which sends the reader to look at the punctuation. Nine
        // words behave this way (out, in, pwm, pullup, can, big, little,
        // integer, unsigned); say which one it was.
        //
        // Not after #when: what follows it is a CONDITION, not a name, and
        // `#when !Busy' was refused as "! is a reserved word".
        if ((i != D_WHEN) && (i != D_IMPORT) && (num > 2) &&
    	(tv[2].t != WORD) &&
    	(tv[2].t != NEWLINE) && (tv[2].t < T_LAST)) {
    	if (csp_set_error(st, ERR_RESERVED_NAME))
    	    csp_set_err_arg_rostr(st,
    		0, (rostring_t)ro_ptr(&tok_table[tv[2].t].name));
    	return -1;
        }
        if (i >= 0) {
    	// #when declares no type: it makes a hidden #local for the
    	// condition and gates the block on it. Nothing for the switch.
    	if (i == D_WHEN)
    	    r = csp_parse_when(st, tv, 2, num);
    	else if (i == D_ELSE)
    	    r = csp_parse_else(st, tv, 2, num);
    	// #annotate is metadata for TOOLS that read the source -- a
    	// widget kind, a tuning range, a property in prose. Skipped
    	// ENTIRELY: not a declaration, never in a ROM, nothing on a
    	// board. The tokens are already scanned, so dropping the line
    	// is all there is to do. utils/candyspeak.erl checks that the
    	// target exists; nothing checks the keys, on purpose -- the
    	// tool named in the annotation owns that space.
    	else if (i == D_ANNOTATE)
    	    r = 0;
    	else if (i == D_IMPORT)
    	    r = csp_parse_import(st, tv, 2, num);
    	else
    	switch(decl_table_code(i)) {
    	case DECL_STATES:  // '#' 'states' WORD ... WORD
    	    r = csp_parse_states(st, tv, 2, num);
    	    break;
    	case DECL_ROUTE:
    	    r = csp_parse_route(st, tv, &sm);
    	    break;
    	default:
    	    r = -1;
    	    csp_set_error(st, ERR_SYNTAX);
    	    break;
    	}
        }
        else {
    	r = csp_parse_object(st, tv, num, &sm);
        }
    }
    else if (tv[0].t == GT) {
        r = csp_parse_immediate(st, tv, 1, num);
    }
    else if ((sm.act == A_pack) || (sm.act == A_unpack) ||
    	 (sm.act == A_pack_guarded) || (sm.act == A_unpack_guarded))
        r = csp_parse_pack(st, tv, num, &sm);   // <buf> <<=/>>= <fields>
    else {
        r = csp_parse_rule(st, tv, num, &sm);
    }
    return r;
}

#ifdef CSP_EXPAND
/* ------------------------------------------------------------ expansion
 *
 *   [i=0..5] CLed[i] = (CarReq >> i) & 1          the line, once per i
 *   #local Up = [| i=0..4 : UBtn[i] << i]          (t0 | t1 | ... | t4)
 *
 * A binder is `name=lo..hi'; more of them nest, the later inside the earlier,
 * and a bound may use an earlier name (`i=0..4, j=i+1..5'). Any other item
 * is a FILTER, a constant condition the values must meet (`i % 2 == 0').
 * The name is a CONSTANT in each copy -- `B[i]' is B's own element, as cheap
 * as a name -- and it must not be one the program has. A reduction's op is
 * | & ^ + * && ||; with no values it is the op's identity.
 *
 * Done on the tokens, before the grammar sees the line: what comes out is an
 * ordinary line, so nothing after this knows. A host's (CSP_EXPAND): a board
 * that compiles takes the program from a host already written out.
 */
#define FOR_MAX   4        // names on one line
#define FOR_COUNT 256      // copies one expansion may make

typedef struct {
    tstr_t name[FOR_MAX];
    int32_t val[FOR_MAX];
    int nb;
    int count;
} for_env_t;

typedef int (*for_emit_t)(csp_rt_t* st, void* ctx, const for_env_t* e);

static int tstr_same(const tstr_t* a, const tstr_t* b)
{
    return (a->len == b->len) && (memcmp(a->ptr, b->ptr, a->len) == 0);
}

// tv[a] .. tv[b-1] with every name the expansion has as its value. A name
// after a '.' is a part or a member, one before a '(' a call: not these.
static void for_subst(token_t* tv, int a, int b, const for_env_t* e)
{
    int k, j;

    for (k = a; k < b; k++) {
	if (tv[k].t != WORD)
	    continue;
	if (((k > 0) && (tv[k-1].t == DOT)) ||
	    ((k + 1 < b) && (tv[k+1].t == LP)))
	    continue;
	for (j = e->nb - 1; j >= 0; j--) {
	    if (tstr_same(&tv[k].v.str, &e->name[j])) {
		tv[k].t = INT;
		tv[k].v.val.i = e->val[j];
		break;
	    }
	}
    }
}

// Where the item at a ends: the next ',' outside brackets, or b. With
// dd, the item's '..' outside brackets (-1 when there is none).
static int for_item(const token_t* tv, int a, int b, int* dd)
{
    int d = 0;

    *dd = -1;
    for (; a < b; a++) {
	tok_t t = tv[a].t;
	if ((t == LP) || (t == LB))
	    d++;
	else if ((t == RP) || (t == RB))
	    d--;
	else if (d == 0) {
	    if (t == COMMA)
		break;
	    if ((t == DOTDOT) && (*dd < 0))
		*dd = a;
	}
    }
    return a;
}

// The ']' that closes the '[' at a, or -1.
static int for_close(const token_t* tv, int a, int n)
{
    int d = 0;

    for (; a < n; a++) {
	if (tv[a].t == LB)
	    d++;
	else if ((tv[a].t == RB) && (--d == 0))
	    return a;
    }
    return -1;
}

// tv[a] .. tv[b-1], the expansion's names put in, as a constant.
static int for_eval(csp_rt_t* st, const token_t* tv, int a, int b,
		    const for_env_t* e, token_t* sc, int32_t* v)
{
    value_t x;

    if (b <= a) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    memcpy(sc, &tv[a], (b - a) * sizeof(token_t));
    for_subst(sc, 0, b - a, e);
    if (csp_const_val(st, sc, 0, b - a, V_INTEGER, &x) < 0) {
	csp_clr_error(st);
	csp_set_error(st, ERR_FOR_CONST);
	return -1;
    }
    *v = x.i;
    return 0;
}

// Is s a name the program, or the expansion, already has?
static int for_taken(csp_rt_t* st, const for_env_t* e, const tstr_t* s)
{
    vtype_t vt;
    value_t v;
    int j;

    for (j = 0; j < e->nb; j++)
	if (tstr_same(&e->name[j], s))
	    return 1;
    return (csp_lookup_decl(st, s) != BAD_INDEX) ||
	(def_lookup_local(st, s) != BAD_INDEX) ||
	(lookup_state(st, s) >= 0) ||
	def_lookup(st, s, &vt, &v);
}

// Every combination the items tv[a] .. tv[b-1] allow, emit called with each.
static int for_walk(csp_rt_t* st, const token_t* tv, int a, int b,
		    for_env_t* e, token_t* sc, for_emit_t emit, void* ctx)
{
    int x, dd, nxt;
    int32_t lo, hi, v;

    if (a >= b) {
	if (++e->count > FOR_COUNT) {
	    if (csp_set_error(st, ERR_TOO_MANY_PARTS))
		csp_set_err_arg_int(st, 0, FOR_COUNT);
	    return -1;
	}
	return emit(st, ctx, e);
    }
    x = for_item(tv, a, b, &dd);
    nxt = (x < b) ? x + 1 : b;
    if ((tv[a].t == WORD) && (a + 1 < x) && (tv[a+1].t == EQ) && (dd > a)) {
	if (for_taken(st, e, &tv[a].v.str)) {
	    if (csp_set_error(st, ERR_FOR_SHADOW)) {
		csp_set_err_arg_tstr(st, 0, &tv[a].v.str);
		csp_set_err_arg_tstr(st, 1, &tv[a].v.str);
	    }
	    return -1;
	}
	if (e->nb >= FOR_MAX) {
	    if (csp_set_error(st, ERR_TOO_MANY_PARTS))
		csp_set_err_arg_int(st, 0, FOR_MAX);
	    return -1;
	}
	if ((for_eval(st, tv, a + 2, dd, e, sc, &lo) < 0) ||
	    (for_eval(st, tv, dd + 1, x, e, sc, &hi) < 0))
	    return -1;
	e->name[e->nb++] = tv[a].v.str;
	for (v = lo; v <= hi; v++) {
	    e->val[e->nb - 1] = v;
	    if (for_walk(st, tv, nxt, b, e, sc, emit, ctx) < 0) {
		e->nb--;
		return -1;
	    }
	}
	e->nb--;
	return 0;
    }
    if (for_eval(st, tv, a, x, e, sc, &v) < 0)
	return -1;
    return v ? for_walk(st, tv, nxt, b, e, sc, emit, ctx) : 0;
}

static int is_redop(tok_t t)
{
    return (t == BAR) || (t == AMP) || (t == CIRC) || (t == PLUS) ||
	(t == ASTERISK) || (t == AMPAMP) || (t == BARBAR);
}

typedef struct {
    token_t* out;
    int no;
    const token_t* body;
    int nbody;
    token_t op;
    int first;
} red_ctx_t;

static int too_long(csp_rt_t* st)
{
    if (csp_set_error(st, ERR_TOO_MANY_TOKENS))
	csp_set_err_arg_int(st, 0, MAX_LINE_TOKENS);
    return -1;
}

// One term of a reduction: (body), its names put in, after the op.
static int red_emit(csp_rt_t* st, void* ctx, const for_env_t* e)
{
    red_ctx_t* c = (red_ctx_t*) ctx;

    if (c->no + c->nbody + 3 > MAX_LINE_TOKENS)
	return too_long(st);
    if (!c->first)
	c->out[c->no++] = c->op;
    c->first = 0;
    c->out[c->no].t = LP;
    c->no++;
    memcpy(&c->out[c->no], c->body, c->nbody * sizeof(token_t));
    for_subst(c->out, c->no, c->no + c->nbody, e);
    c->no += c->nbody;
    c->out[c->no].t = RP;
    c->no++;
    return 0;
}

// Every `[<op> i=a..b, ... : <expr>]' on the line written out in place, the
// outermost first -- an inner one is then written out once per value of the
// outer names, with them put in.
NOINLINE static int for_reduce(csp_rt_t* st, token_t* tv, size_t* np)
{
    token_t out[MAX_LINE_TOKENS];
    token_t sc[MAX_LINE_TOKENS];
    for_env_t e;
    red_ctx_t c;
    int n = (int) *np;
    int k, m, col, dd;

    for (k = 0; k + 3 < n; k++) {
	if ((tv[k].t != LB) || !is_redop(tv[k+1].t) ||
	    (tv[k+2].t != WORD) || (tv[k+3].t != EQ))
	    continue;
	if ((m = for_close(tv, k, n)) < 0) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	// the ':' after the items, outside brackets
	for (col = k + 2; col < m; col = for_item(tv, col, m, &dd) + 1) {
	    int j, d = 0;
	    for (j = col; j < m; j++) {
		if ((tv[j].t == LP) || (tv[j].t == LB)) d++;
		else if ((tv[j].t == RP) || (tv[j].t == RB)) d--;
		else if ((d == 0) && ((tv[j].t == COLON) || (tv[j].t == COMMA)))
		    break;
	    }
	    if ((j < m) && (tv[j].t == COLON)) {
		col = j;
		break;
	    }
	    col = j;
	    if (j >= m)
		break;
	}
	if ((col >= m) || (tv[col].t != COLON) || (col + 1 >= m)) {
	    csp_set_error(st, ERR_SYNTAX);
	    return -1;
	}
	memcpy(out, tv, k * sizeof(token_t));
	c.out = out;
	c.no = k;
	c.body = &tv[col + 1];
	c.nbody = m - col - 1;
	c.op = tv[k+1];
	c.first = 1;
	e.nb = 0;
	e.count = 0;
	out[c.no].t = LP;
	c.no++;
	if (for_walk(st, tv, k + 2, col, &e, sc, red_emit, &c) < 0)
	    return -1;
	if (c.first) {                  // no values: the op's identity
	    out[c.no].t = INT;
	    out[c.no].v.val.i = (c.op.t == AMP) ? -1 :
		((c.op.t == ASTERISK) || (c.op.t == AMPAMP)) ? 1 : 0;
	    c.no++;
	}
	if (c.no + 1 + (n - m - 1) > MAX_LINE_TOKENS)
	    return too_long(st);
	out[c.no].t = RP;
	c.no++;
	memcpy(&out[c.no], &tv[m + 1], (n - m - 1) * sizeof(token_t));
	c.no += n - m - 1;
	memcpy(tv, out, c.no * sizeof(token_t));
	n = c.no;
	k--;                            // from here again: an inner one
    }
    *np = (size_t) n;
    return 0;
}

typedef struct {
    char* line;                         // the source line, scanned again
    token_t* tv;                        // for each copy
} line_ctx_t;

// One copy of a `[...] <statement>' line: scanned again -- the parse
// functions write in the tokens -- the names put in, compiled.
static int line_emit(csp_rt_t* st, void* ctx, const for_env_t* e)
{
    line_ctx_t* c = (line_ctx_t*) ctx;
    size_t num = MAX_LINE_TOKENS;
    int b;

    if (csp_scan_line(st, c->line, c->tv, &num) < 0)
	return -1;
    b = for_close(c->tv, 0, (int) num);
    num -= (size_t)(b + 1);
    memmove(c->tv, &c->tv[b + 1], num * sizeof(token_t));
    if (num == 0) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    for_subst(c->tv, 0, (int) num, e);
    if (for_reduce(st, c->tv, &num) < 0)
	return -1;
    return parse_stmt(st, c->tv, num);
}

// The line str, tv its tokens: a `[i=a..b, ...] <statement>' compiled once
// for each combination, or any other line once.
NOINLINE static int for_line(csp_rt_t* st, char* str, token_t* tv, size_t num)
{
    token_t copy[MAX_LINE_TOKENS];
    token_t sc[MAX_LINE_TOKENS];
    line_ctx_t c;
    for_env_t e;
    int b;

    if ((num < 4) || (tv[0].t != LB) || (tv[1].t != WORD) || (tv[2].t != EQ)) {
	if (for_reduce(st, tv, &num) < 0)
	    return -1;
	return parse_stmt(st, tv, num);
    }
    if ((b = for_close(tv, 0, (int) num)) < 0) {
	csp_set_error(st, ERR_SYNTAX);
	return -1;
    }
    c.line = str;
    c.tv = copy;
    e.nb = 0;
    e.count = 0;
    return for_walk(st, tv, 1, b, &e, sc, line_emit, &c);
}
#endif

/* ------------------------------------------------------------ --sim
 *
 * A simulation is a program of its own, compiled after the program it drives
 * and run in the same cycles. It is the WORLD: it writes the program's
 * inputs and reads its outputs, and nothing else of it -- not a variable,
 * not a state, not a timer -- so the program cannot come to depend on it,
 * and leaving it out on a board leaves the program as it was. The program's
 * #constants it may read: they are the drawing it was built from.
 */
#ifdef CSP_FAULTS
// set_fault(X, stuck1) and clear_fault(X, stuck1): the mode is a WORD, varp's
// own, and becomes its number here, before the line is parsed -- a mode is no
// name the program has. Only a simulation may break the program's inputs: in
// the program itself the call is an error, whatever its mode.
NOINLINE static int fault_words(csp_rt_t* st, token_t* tv, size_t num)
{
    int k, j, d;

    for (k = 0; k + 1 < (int) num; k++) {
	tstr_t* s = &tv[k].v.str;
	if ((tv[k].t != WORD) || (tv[k+1].t != LP))
	    continue;
	if (!(((s->len == 9) && (ro_memcmp(s->ptr, s_set_fault, 9) == 0)) ||
	      ((s->len == 11) && (ro_memcmp(s->ptr, s_clear_fault, 11) == 0))))
	    continue;
	if (!st->cs->sim_base) {
	    if (csp_set_error(st, ERR_SIM_ONLY))
		csp_set_err_arg_tstr(st, 0, s);
	    return -1;
	}
	// the second argument: past the first comma at the call's own depth
	for (j = k + 2, d = 1; (j < (int) num) && (d > 0); j++) {
	    if ((tv[j].t == LP) || (tv[j].t == LB)) d++;
	    else if ((tv[j].t == RP) || (tv[j].t == RB)) d--;
	    else if ((d == 1) && (tv[j].t == COMMA)) break;
	}
	if ((j + 1 < (int) num) && (d == 1) && (tv[j+1].t == WORD)) {
	    tstr_t* w = &tv[j+1].v.str;
	    int m = csp_fault_mode(w->ptr, w->len);
	    if (m == FAULT_NONE) {
		if (csp_set_error(st, ERR_FAULT_MODE))
		    csp_set_err_arg_tstr(st, 0, w);
		return -1;
	    }
	    tv[j+1].t = INT;
	    tv[j+1].v.val.i = m;
	}
    }
    return 0;
}
#endif

NOINLINE static int sim_check(csp_rt_t* st, const token_t* tv, size_t num)
{
    int k, d = 0, rhs = 0;
    int decl_line = (num > 1) && (tv[0].t == HASH);

    for (k = 0; k < (int) num; k++) {
	index_t ix;
	int kind, write;

	switch (tv[k].t) {
	case LP: case LB: d++; continue;
	case RP: case RB: d--; continue;
	case QUEST: if (d == 0) rhs = 2; continue;
	case EQ: case RIMP: if ((d == 0) && (rhs == 0)) rhs = 1; continue;
	case COMMA: if ((d == 0) && (rhs == 1)) rhs = 0; continue;
	case WORD: break;
	default: continue;
	}
	// a part or a member, a call, a declaration's own new name
	if (((k > 0) && (tv[k-1].t == DOT)) ||
	    ((k + 1 < (int) num) && (tv[k+1].t == LP)) ||
	    (decl_line && (k <= 2)))
	    continue;
	if ((ix = csp_lookup_decl(st, &tv[k].v.str)) == BAD_INDEX)
	    continue;
	if (INDEX(ix) >= st->cs->sim_base)
	    continue;                   // its own
	kind = decl(st, INDEX(ix), type);
	write = !decl_line && (rhs == 0) && (d == 0);
	if ((kind == DECL_CONSTANT) && !write)
	    continue;
	if ((kind != DECL_DIGITAL) && (kind != DECL_ANALOG)) {
	    if (csp_set_error(st, ERR_SIM_NAME))
		csp_set_err_arg_tstr(st, 0, &tv[k].v.str);
	    return -1;
	}
	if (write && !(decl(st, INDEX(ix), dir) & DIR_IN)) {
	    if (csp_set_error(st, ERR_SIM_WRITE))
		csp_set_err_arg_tstr(st, 0, &tv[k].v.str);
	    return -1;
	}
    }
    return 0;
}

NOINLINE int csp_parse(csp_rt_t* st, char* str)
{
    token_t tv[MAX_LINE_TOKENS];
    size_t num = MAX_LINE_TOKENS;
    reg_allocator_t alloc;
    int n;

    st->cs->ap = &alloc;
    csp_stack_mark();     // tv[MAX_LINE_TOKENS] is already on the stack here
    while((n = csp_scan_line(st, str, tv, &num)) > 0) {
	int r;
	char* line = str;
	str += n;
	alloc_init(st->cs->ap);
	// A FRESH ERROR SLATE PER LINE. csp_set_error only writes when the slot is
	// ERR_OK, so one error left standing silences every later one and, worse,
	// is reported against whatever line happens to come next.
	//
	// Errors are set on paths that then SUCCEED. pmatch tries the alternatives
	// of a {choice} in turn, and a failing alternative can set ERR_SYNTAX on
	// its way out; the next alternative matches, the declaration is built
	// correctly, and the flag stays. `#field HB:1 F[14]` did exactly that --
	// the long `[a..b]` alternative is tried first, fails at the '..', and the
	// single-bit form then matched perfectly. The field was declared right and
	// every following line in the file reported `syntax error`, including a
	// blank one.
	//
	// The REPL never saw it because csp_process_line clears the error itself
	// before each line. This is the same thing for the file path.
	csp_clr_error(st);
#ifdef CSP_FAULTS
	if (fault_words(st, tv, num) < 0)
	    r = -1;
	else
#endif
	if (st->cs->sim_base && (sim_check(st, tv, num) < 0))
	    r = -1;
	else {
#ifdef CSP_EXPAND
	    r = for_line(st, line, tv, num);
#else
	    (void) line;
	    r = parse_stmt(st, tv, num);
#endif
	}
	if (r < 0)
	    return -1;
	// AFTER the line, not before: parse_file starts the count at 1, so an
	// error on line N has to leave ps.line at N, not N+1. Incrementing first
	// made every reported line one too high -- the constant off-by-one under
	// the per-comment drift above.
	st->ps.line++;
	num = MAX_LINE_TOKENS;
    }
    return n;
}


#endif /* !CSP_EXEC_ONLY */
