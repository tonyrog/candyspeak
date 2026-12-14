// Dump functions for debugging and inspection
// but also generate C code for builtin eeprom code
//
#include <stdio.h>
#include <stdarg.h>
#include <ctype.h>
#include "csp.h"
#include "csp_words.h"
#include "csp_compile.h"
#include "csp_dump.h"
#include "csp_print.h"

// A declaration's start value as the node holds it: a float's is IEEE bits.
static value_t decl_init_v(vtype_t vt, value_t v)
{
    if (CSP_MASK(vt, TYPE_BITS) == V_FLOAT)
	v.f = fv_from_ieee(v.u);
    return v;
}
#include "csp_expr.h"

// NOT tier-gated. This whole file takes FILE* and prints with fprintf, and it is
// not in the Arduino build at all (CandySpeak/ symlinks csp_rt/csp_compile/
// csp_print/... and not this) -- so an embedded node never compiles a byte of
// it, with or without a guard. Gating it only shrank the HOST exec binary, at
// the price of -P/-C/-s/-L disappearing from it, which is where the test
// harness reads state from.
//
// FILE* is exactly why it stays out of the runtime: csp_print.c prints through
// csp_print_* and takes its file handle as void*, deliberately, so a target
// pulls in no stdio. Anything here that wanted to run on a board would have to
// be rewritten onto that API, not moved.

extern const op_entry_t decl_table[];
extern const op_entry_t tok_table[];
//extern const op_info_t op_info[];

// Helper to print fvalue_t (works for both float and fixpoint)
static void fprint_fvalue(FILE* f, fvalue_t v)
{
#if FVALUE_IS_FIXPOINT
    // Take BOTH halves from the magnitude and put the sign back by hand.
    // FIX_TO_INT is an arithmetic shift, so for a negative value it is FLOOR,
    // not truncation -- pairing that integer part with a fraction taken from
    // the magnitude printed -2.5 as "-3.500000", a whole unit out. Negating
    // through uint32_t also keeps INT32_MIN out of undefined behaviour.
    // Same shape as csp_print_fixpoint, which had it right all along.
    int neg = (v < 0);
    uint32_t absv = neg ? -(uint32_t)v : (uint32_t)v;
    uint32_t intpart = absv >> FIX_SHIFT;
    uint32_t fracpart = absv & FIX_MASK;
    // Use 64-bit to avoid overflow: fracpart * 1000000 can exceed 32 bits
    fracpart = (uint32_t)(((uint64_t)fracpart * 1000000) >> FIX_SHIFT);
    fprintf(f, "%s%u.%06u", neg ? "-" : "", intpart, fracpart);
#else
    fprintf(f, "%f", v);
#endif
}

static const char spaces[] = "                ";

static const char* indent(int lev)
{
    int pos = (sizeof(spaces)-1) - 2*lev;
    if (pos < 0)
	return "...";
    return spaces + pos;
}

void csp_fprint_tag(FILE* f, csp_rt_t* st, index_t n)
{
    int i = INDEX(n);
    // OBJ(n) is the selector, so "which object" is whatever context the caller
    // bound. A list walked with csp_io_at/csp_timer_at has st->cur pointing at
    // the entry's owner; everything else is global or the module being listed.
    if (OBJ(n) == GLOBAL)
	fprintf(f, "{%c,%d}", csp_tag(st,n), i);
    else if (st->cur == 0)
	fprintf(f, "{cur,%c,%d}", csp_tag(st,n), i);
    else
	fprintf(f, "{%d,%c,%d}", st->cur, csp_tag(st,n), i);
}

void csp_print_tag(csp_rt_t* st, index_t n)
{
    csp_fprint_tag(stdout, st, n);
}

// const: it only reads. The caller now hands it a pointer that has been through
// ro_maybe_ptr, which is const because what it points at is read-only in either
// address space.
void csp_fprint_escaped_string(FILE* f, const char* ptr, int len)
{
    fputc('"', f);
    while(len--) {
	int c = *ptr++;
	if (isprint(c))
	    fputc(c, f);
	else {
	    switch(c) {
	    case '\f': fputc('\\', f); fputc('f', f); break;
	    case '\n': fputc('\\', f); fputc('n', f); break;
	    case '\r': fputc('\\', f); fputc('r', f); break;
	    case '\t': fputc('\\', f); fputc('t', f); break;
	    case '\v': fputc('\\', f); fputc('v', f); break;
	    case '\b': fputc('\\', f); fputc('b', f); break;
	    case '\a': fputc('\\', f); fputc('a', f); break;
	    default: fprintf(f, "\\%03o", c); break;
	    }
	}
    }
    fputc('"', f);
}

void csp_fprint_value(FILE* f, csp_rt_t* st, vtype_t vt, value_t val)
{
    switch(vt) {
    case V_TIMER:    fprintf(f, "%u", val.t.val); break;
    case V_DIGITAL:  fprintf(f, "%u", val.d.val); break;
    case V_ANALOG:   fprintf(f, "%u", val.a.val); break;
    case V_INTEGER:  fprintf(f, "%d", val.i); break;
    case V_UNSIGNED: fprintf(f, "16#%x", val.u); break; // fixme lang
    case V_FLOAT:    fprint_fvalue(f, val.f); break;
    case V_STRING:
	// val.s == 0 is the "no string" sentinel: new_string() never returns 0
	// (the length byte would sit at offset -1). String constants leave their
	// runtime value slot at 0, so guard before reading the length prefix.
	if (val.s <= 0)
	    fputs("\"\"", f);
	else
	    csp_fprint_escaped_string(f, ro_maybe_ptr(csp_str_at(st, val.s)), csp_str_len(st, val.s));
	break;
    default: fprintf(f, "???"); break;
    }
}

void dump_edge_list(FILE* f, csp_rt_t* st, index_t ix)
{
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    int n;
    int i = INDEX(ix);
    fprintf(f, "[");
    if ((n = st->es.idg[i])) {
	int j;
	int base = st->es.ofs[i];
	for (j = 0; j < n; j++) {
	    index_t rule = st->es.edg[base+j];  // parent node
	    if (j > 0) fputc(',', f);
	    fprintf(f, "%d", rule);
	}
    }
    fprintf(f, "]");
#endif
}

index_t csp_dump_rule(FILE* f, int lev, csp_rt_t* st, int i, char* eot)
{
    index_t ix = MAKE_INDEX(0,i);
    switch(decl(st,i,type)) {
    case DECL_VARIABLE:
    case DECL_DIGITAL:
    case DECL_ANALOG:
    case DECL_FIELD:
    case DECL_BUFFER:   // pack (Buf <<= ...) makes a buffer a reactive target
    case DECL_TIMER:
	fprintf(f, "%s", indent(lev));
	fprintf(f, "{rules,%d,'%.*s',", i, DNAME(st, ix));
	dump_edge_list(f, st, ix);
	fprintf(f, "}%s\n", eot);
	break;
    default:
	break;
    }
    return i+1;
}

index_t csp_dump_instr(FILE* f, int lev, csp_rt_t* st, int i, char* eot)
{
    // Track OP_SETO the way the runtime does: it names the object for the ONE
    // instruction after it, and csp_fprint_tag reads st->cur to render that. A
    // dump runs outside execution, so borrowing st->cur is safe as long as the
    // one-shot is cleared again -- which is what the reset below the switch is.
    int seto = (instr(st,i,op) == OP_SETO);

    // Identifier text, not code. Report the run and step over it -- rendering
    // the payload as instructions is how a name like "State" came out as
    // {instr,12,'LDP',[r5,{ ,9237},9]}, and it broke the dump's own syntax.
    if (instr(st,i,op) == OP_SEGMENT) {
	unsigned nsl = instr(st, i, sg_num);
	fprintf(f, "%s{instr,%d,'SEGMENT',[{slots,%u},{used,%u}]}%s\n",
		indent(lev), i, nsl, (unsigned)instr(st, i, sg_used), eot);
	return (index_t)(i + nsl + 1);
    }

    fprintf(f, "%s", indent(lev));
    switch(instr(st,i,op)) {
    case OP_SETO:
	fprintf(f, "{instr,%d,'SETO',[%d]}%s\n",
		i, instr(st, i, o_obj), eot);
	st->cur = (uint8_t)instr(st, i, o_obj);
	break;
    case OP_SETOX:
	// No st->cur to borrow: the object is in a register and is not known
	// until the program runs. `seto` stays false above, so the access that
	// follows renders against the global base -- the honest rendering of
	// "which element depends on the run".
	fprintf(f, "{instr,%d,'SETOX',[r%d,{len,%u},{stride,%u}%s]}%s\n",
		i, instr(st, i, ox_x), instr(st, i, ox_len),
		instr(st, i, ox_stride),
		instr(st, i, ox_bits) ? ",bits" : "", eot);
	break;
    case OP_NOP:
	fprintf(f, "{instr,%d,'NOP'}%s\n",
		i, eot);
	break;
    case OP_NEXT:
	fprintf(f, "{instr,%d,'NEXT',[r%d]}%s\n",
		i, instr(st, i, x_x), eot);
	break;
    case OP_LD:
	fprintf(f, "{instr,%d,'LD',[r%d,",
		i,
		instr(st, i, m_x));
	csp_fprint_tag(f, st, instr(st, i, m_mem));
	fprintf(f, "]}%s\n", eot);
	break;
    case OP_LDP:
	fprintf(f, "{instr,%d,'LDP',[r%d,",
		i, instr(st, i, m_x));
	csp_fprint_tag(f, st, instr(st, i, m_mem));
	fprintf(f, ",%d]}%s\n", instr(st, i, m_y), eot);
	break;
    case OP_ST:
	fprintf(f, "{instr,%d,'ST',[r%d,",
		i, instr(st, i, m_x));
	csp_fprint_tag(f, st, instr(st, i, m_mem));
	fprintf(f, "]}%s\n", eot);
	break;
    case OP_STP:
	fprintf(f, "{instr,%d,'STP',[r%d,",
		i, instr(st, i, m_x));
	csp_fprint_tag(f, st, instr(st, i, m_mem));
	fprintf(f, ",%d]}%s\n", instr(st, i, m_y),eot);
	break;	
    case OP_STIMP:
	fprintf(f, "{instr,%d,'STIMP',[r%d,",
		i, instr(st, i, m_x));
	csp_fprint_tag(f, st, instr(st, i, m_mem));
	fprintf(f, "]}%s\n", eot);
	break;
    case OP_CHG:
	fprintf(f, "{instr,%d,'CHG',[r%d,",
		i, instr(st, i, m_x));
	csp_fprint_tag(f, st, instr(st, i, m_mem));
	fprintf(f, "]}%s\n", eot);
	break;
    case OP_TMO:
	fprintf(f, "{instr,%d,'TMO',[r%d,",
		i, instr(st, i, m_x));
	csp_fprint_tag(f, st, instr(st, i, m_mem));
	fprintf(f, "]}%s\n", eot);
	break;
    case OP_LI:
	fprintf(f, "{instr,%d,'LI',[r%d,%d]}%s\n",
		i,
		instr(st, i, i_x),
		instr(st, i, i_imm),
		eot);
	break;
    case OP_LIU:
	fprintf(f, "{instr,%d,'LIU',[r%d,%u]}%s\n",
		i,
		instr(st, i, i_x),
		(uint16_t)instr(st, i, i_imm),
		eot);
	break;
    case OP_LIH:
	fprintf(f, "{instr,%d,'LIH',[r%d,16#%04x]}%s\n",
		i,
		instr(st, i, i_x),
		(uint16_t)instr(st, i, i_imm),
		eot);
	break;
    case OP_LIFH:
	fprintf(f, "{instr,%d,'LIFH',[r%d,16#%04x%s]}%s\n",
		i,
		instr(st, i, i_x),
		(uint16_t)instr(st, i, i_imm),
		instr(st, i, i_lz) ? ",lz" : "",
		eot);
	break;
    case OP_STI:  // store immediate to memory (no result register)
	fprintf(f, "{instr,%d,'STI',[", i);
	csp_fprint_tag(f, st, instr(st, i, mi_mem));
	fprintf(f, ",%d", instr(st, i, mi_imm));
	fprintf(f, "]}%s\n", eot);
	break;
    case OP_ARG:
	fprintf(f, "{instr,%d,'ARG',[r%d,%d]}%s\n",
		i,
		instr(st, i, i_x),
		instr(st, i, i_imm),
		eot);
	break;
    case OP_CALL:
	fprintf(f, "{instr,%d,'CALL',[r%d,%s,16#%04x]}%s\n",
		i,
		instr(st, i, f_x),
		(instr(st, i, f_usr) ?
		 st->ufuncs[instr(st, i, f_idx)].name :
		 csp_builtin_funcs[instr(st, i, f_idx)].name),
		instr(st, i, f_avt),	
		eot);
	break;
    // `implicit' is the State gate a bare rule carries -- it runs in INIT and
    // NORMAL only, which a rule inside an #in block does not need. Printed
    // because a reader of this dump cannot tell the two apart otherwise:
    // utils/csp_to_c.erl translates from it.
    case OP_RULE:
	fprintf(f, "{instr,%d,'RULE',[r%d,%d%s]}%s\n",
		i,
		instr(st, i, r_cnd), instr(st, i, r_nxt),
		instr(st, i, r_implicit) ? ",implicit" : "", eot);
	break;
    case OP_NINSTATE:
	fprintf(f, "{instr,%d,'NINSTATE',[r%d,%d,%d]}%s\n",
		i,
		instr(st, i, in_x), instr(st, i, in_imm), instr(st, i, in_nxt), eot);
	break;	
    case OP_INSTATE:
	fprintf(f, "{instr,%d,'INSTATE',[r%d,%d,%d]}%s\n",
		i,
		instr(st, i, in_x), instr(st, i, in_imm), instr(st, i, in_nxt), eot);
	break;
    case OP_ENTER: {
	index_t mx = instr(st, i, e_mx);
	int n = instr(st, i, e_num);
	int j;
	fprintf(f, "{instr,%d,'ENTER','%.*s',[{n,%d}],[\n",
		i, DNAME(st, mx), n);
	// By SLOT, up to and including the LEAVE at i + n + 1 -- the runtime
	// skips the body with n + 2. Counting instructions overran it: a SEGMENT
	// is one instruction and several slots, so a body with strings in it went
	// on past its LEAVE and swallowed the NEWs after it.
	j = i + n + 1;
	i++;
	while (i <= j)
	    i = csp_dump_instr(f, lev+1, st, i, (i == j) ? "" : ",");
	fprintf(f, "]}%s\n", eot);
	return i; // do not update after module block
    }
    case OP_LEAVE: {
	index_t mx = instr(st, i, v_mx);
	int n = instr(st, i, v_num);
	fprintf(f, "{instr,%d,'LEAVE','%.*s',[{n,%d}]}%s\n",
		i, DNAME(st,mx), n, eot);
	break;
    }
    case OP_NEW: {
	index_t obj = instr(st, i, n_obj);
	index_t mx  = decl(st, INDEX(obj), mq_mx);
	index_t ent = decl(st, INDEX(mx), md_ent);   // from the declaration now
	unsigned m       = decl(st, INDEX(obj), mq_m);
	fprintf(f, "{instr,%d,'NEW',\"%.*s\",\"%.*s\",[{ent,%d},{obj,%u}]}%s\n",
		i, DNAME(st, mx), DNAME(st, obj), 
		INDEX(ent), m, eot);
	break;
    }
    default:
	switch(csp_opcode_arity(instr(st,i,op))) {
	case 1:
	    fprintf(f, "{instr,%d,'%s',[r%d,r%d]}%s\n",
		    i,
		    ro_maybe_ptr(csp_opcode_name(instr(st,i,op))),
		    instr(st, i, a_x),
		    instr(st, i, a_y),
		    eot);
	    break;	    
	// `unsigned' when the compiler set csp_instr_alu_t.u: the seven
	// operators that read a sign (/ % >> < <=) take the other arm then.
	case 2:
	    fprintf(f, "{instr,%d,'%s',[r%d,r%d,r%d%s]}%s\n",
		    i,
		    ro_maybe_ptr(csp_opcode_name(instr(st,i,op))),
		    instr(st, i, a_x),
		    instr(st, i, a_y),
		    instr(st, i, a_z),
		    instr(st, i, a_u) ? ",unsigned" : "",
		    eot);
	    break;
	}
    }
    if (!seto)
	st->cur = 0;    // one-shot consumed (or none was armed)
    return i+1;
}

// `m` is a REAL object number (0 = global), not the selector bit of an encoded
// index -- the index cannot carry one any more, so the caller passes it.
//
// An array element after the first is a continuation with no name of its own,
// so it is printed as its head's name and subscript, `P[3]`. It used to come
// out as "", which only meant something next to the elements before it -- and
// a --delta dump leaves those out, so the panel put every change on P[0..].
// The head is P[0]: every element indexed, as /list and /state name them.
void csp_dump_var_name(FILE* f, csp_rt_t* st, int m, index_t di)
{
    index_t hd = di;

    while (decl(st, hd, cont) && (hd > 0))
	hd--;
    if (m != GLOBAL) {
	index_t obj = csp_object_decl(st, m);
	fprintf(f, "%.*s.", DNAME(st, obj));
    }
    fprintf(f, "%.*s", DNAME(st, hd));
    if ((hd != di) || (csp_array_len(st, hd) > 1))
	fprintf(f, "[%d]", (int)(di - hd));
}

// --delta: dump only what differs from the last dump. The panel reads this
// stream sixty times a second, and a full dump of bridgezone is twelve
// kilobytes of which almost nothing moved; it already merges what it gets into
// what it had. Off by default: a state file read by the tests is a sequence of
// WHOLE states, and its last one is what the final checks look at.
int csp_dump_delta = 0;

static value_t* dl_val;          // the value each leaf had in the last dump
static uint8_t* dl_have;         // ...and whether it has been dumped at all
static int      dl_cap;
static int      dl_first = 1;    // the first dump is whole either way

// 1 when leaf `slot' should be dumped with value v, remembering it.
static int delta_take(int slot, value_t v)
{
    if (!csp_dump_delta)
	return 1;
    if (slot >= dl_cap) {
	int ncap = slot + 256;
	value_t* nv = realloc(dl_val, ncap * sizeof(value_t));
	uint8_t* nh = realloc(dl_have, ncap);
	if (!nv || !nh) {
	    if (nv) dl_val = nv;
	    if (nh) dl_have = nh;
	    return 1;                   // no memory: dump it, like before
	}
	memset(nh + dl_cap, 0, ncap - dl_cap);
	dl_val = nv;
	dl_have = nh;
	dl_cap = ncap;
    }
    if (dl_have[slot] && (dl_val[slot].u == v.u))
	return 0;
    dl_have[slot] = 1;
    dl_val[slot] = v;
    return 1;
}

// Returns 1 when it wrote an entry -- the caller's comma depends on it.
int csp_dump_var(FILE* f,csp_rt_t* st,
		 char* dtype, char* suffix,
		 int m, int di,
		 int fv, csp_lang_t lang)
{
    // Bind the object so `di` reads out of THIS instance's storage. Listing
    // walks objects from outside any of them, so there is no OP_SETO and no
    // OP_NEW to have done it. 
    index_t ix = MAKE_INDEX(m ? CURRENT : GLOBAL, di);
    if (m)
	csp_ctx_set(st, m);
    if (!delta_take(st_index(st, ix), csp_value(st, ix))) {
	if (m)
	    csp_ctx_reset(st);
	return 0;
    }

    switch(lang) {
    case ERLANG:
	if (!fv) fprintf(f, ",");
	fprintf(f, "{%s,\"", dtype);
	csp_dump_var_name(f, st, m, di);
	fprintf(f, "%s\",", suffix);
	csp_fprint_value(f, st, decl(st,di,vt), csp_value(st, ix));
	fprintf(f, "}");
	break;
    case TEXT:
	fprintf(f, " ");
	csp_dump_var_name(f, st, m, di);
	fprintf(f, "%s=", suffix);
	csp_fprint_value(f, st, decl(st,di,vt),  csp_value(st, ix));
	if (m == 0) fprintf(f, "\n");
	break;
    }
    if (m)
	csp_ctx_reset(st);
    return 1;
}

// A formula #local with no name: a step in a calculation, which nothing outside
// can name or read. The dump left them in as {var,"o5.",0} -- 950 of the 1426
// entries in a bridgezone dump, re-sent every cycle because a step like `Now'
// changes every cycle. /state already skips them. A NAMED local (#local ...
// in / out) stays: it can be read, so it can be watched.
static int nameless_local(csp_rt_t* st, int di)
{
    return decl(st, di, local) && (decl(st, di, name) == 0);
}

// Returns 1 when it wrote the object. With --delta an object none of whose
// members moved is left out; the members are written to a buffer first, since
// the header has to come before them.
int csp_dump_object(FILE* out,csp_rt_t* st,int m,int fo,csp_lang_t lang)
{
    int fv, j;
    index_t obj = csp_object_decl(st, m);
    index_t mx  = decl(st, INDEX(obj), mq_mx);
    int     n   = decl(st, INDEX(mx), md_n);    
    char*   mbuf = NULL;
    size_t  mlen = 0;
    FILE*   f = csp_dump_delta ? open_memstream(&mbuf, &mlen) : out;

    if (f == NULL)
	f = out;
    if (f == out) {
	switch(lang) {
	case ERLANG:
	    if (!fo) fprintf(f, ",");
	    fprintf(f, "{object,\"%.*s.%.*s\",[",
		    DNAME(st, mx), DNAME(st, obj));
	    break;
	case TEXT:
	    fprintf(f, "%.*s.%.*s\n", DNAME(st, mx), DNAME(st, obj));
	    break;
	}
    }
    fv = 1;
    j = 1;
    while(j <= n) {
	int k = INDEX(mx)+j;
	switch(decl(st,k,type)) {
	case DECL_STATES: {
	    // A `#states` inside a module body is a member like any other, but it
	    // holds no per-instance VALUE -- so it is listed by name and number,
	    // not through csp_dump_var, which would read a leaf that is not there.
	    int q;
	    for (q = 0; q < CSP_STATES_PER_DECL; q++) {
		sindex_t np = (sindex_t)csp_states_slot(st, k, (index_t)q);
		if (np == 0)
		    continue;
		if (csp_dump_delta && !dl_first)   // names do not change
		    continue;
		if (lang == ERLANG) {
		    if (!fv) fprintf(f, ",");
		    fprintf(f, "{state,\"%.*s\",%d}",
			    (int)csp_str_len(st, np), ro_maybe_ptr(csp_str_at(st, np)),
			    lookup_state_pos(st, np));
		}
		else {
		    fprintf(f, " state %.*s=%d\n",
			    (int)csp_str_len(st, np), ro_maybe_ptr(csp_str_at(st, np)),
			    lookup_state_pos(st, np));
		}
		fv = 0;
	    }
	    j++;
	    break;
	}
	case DECL_VARIABLE:
	    if (!nameless_local(st, k) &&
		csp_dump_var(f,st,"var","",m,k,fv,lang))
		fv = 0;
	    j++;
	    break;
	case DECL_BUFFER:   // a #buffer member: per-instance storage, like a var
	    if (csp_dump_var(f,st,"var","",m,k,fv,lang)) fv = 0;
	    j++;
	    break;
	case DECL_DIGITAL:
	    if (csp_dump_var(f,st,"digital","",m,k,fv,lang)) fv = 0;
	    j++;
	    break;
	case DECL_ANALOG:
	    if (csp_dump_var(f,st,"analog","",m,k,fv,lang)) fv = 0;
	    j++;
	    break;
	case DECL_FIELD:    // a #field member: a bit-view, reads like a value
	    if (csp_dump_var(f,st,"var","",m,k,fv,lang)) fv = 0;
	    j++;
	    break;
	case DECL_TIMER:
	    if (csp_dump_var(f,st,"timer","",m,k,fv,lang)) fv = 0;
	    if (csp_dump_var(f,st,"var","[t0]",m,k+1,fv,lang)) fv = 0;
	    j += 2;
	    break;
	default:
	    j++;
	    break;
	}
    }
    if (f != out) {                       // --delta: was there anything?
	fclose(f);
	if (fv) {                         // nothing moved: no object at all
	    free(mbuf);
	    return 0;
	}
	switch(lang) {
	case ERLANG:
	    if (!fo) fprintf(out, ",");
	    fprintf(out, "{object,\"%.*s.%.*s\",[",
		    DNAME(st, mx), DNAME(st, obj));
	    break;
	case TEXT:
	    fprintf(out, "%.*s.%.*s\n", DNAME(st, mx), DNAME(st, obj));
	    break;
	}
	fwrite(mbuf, 1, mlen, out);
	free(mbuf);
    }
    switch(lang) {
    case ERLANG:
	fprintf(out, "%s", "]}");
	break;
    case TEXT:
	fprintf(out, "\n");    
	break;
    }    
    return 1;
}

#if defined(CSP_HAVE_FIRED)
// --fired: the rules whose guard held in the cycle just run, and only when the
// set differs from the last one printed -- the same delta the state dump keeps.
// A rule in an #in block that was skipped did not fire; neither did a disabled
// one. Each as {Object, File, Line}, the object "" for the program itself:
//
//   {fired,12,[{"","dl1200.csp",59},{"p0","cpx_m.csp",33}]}.
//
// By WHERE it was written rather than by number, because a module's rule is one
// rule in the numbering and fires once per instance, and an instance line adds
// rules of its own (its bindings) that no source line spells out as one.
void csp_dump_fired(FILE* f, csp_rt_t* st)
{
    static char*  last;
    static size_t last_len;
    char*  buf = NULL;
    size_t len = 0;
    FILE*  m;
    index_t i;
    int q, first = 1;

    if (st->fired_ip == NULL)
	return;
    if ((m = open_memstream(&buf, &len)) == NULL)
	return;
    for (q = 0; q <= (int)st->fired_nq; q++) {
	for (i = 0; i < st->ps.nn; i = instr_next(st, i)) {
	    const char* file;
	    int line;
	    if (!bitset_tst(st->fired_ip, (index_t)(q * st->ps.nn + i)) ||
		!csp_is_rule(st, i))
		continue;
	    line = csp_rule_src(i, &file);
	    if (q == 0)
		fprintf(m, "%s{\"\",", first ? "" : ",");
	    else {
		index_t obj = csp_object_decl(st, q);
		fprintf(m, "%s{\"%.*s\",", first ? "" : ",", DNAME(st, obj));
	    }
	    fprintf(m, "\"%s\",%d}", file, line);
	    first = 0;
	}
    }
    fclose(m);
    if ((last == NULL) || (len != last_len) || memcmp(buf, last, len)) {
	fprintf(f, "{fired,%d,[%s]}.\n", (int)st->cycle, buf);
	free(last);
	last = buf;
	last_len = len;
    }
    else
	free(buf);
}
#endif

#ifdef CSP_FAULTS
// The faults on, a line of their own beside the state: {faults,Cycle,[{"X",
// ["stuck1",...],True},...]}. True is X.true, what the world says; the state
// has X, what the program reads. An empty list when the last one went off.
void csp_dump_faults(FILE* f, csp_rt_t* st)
{
    index_t ix;
    uint16_t modes;
    ivalue_t truev;
    int i, m, fm;

    fprintf(f, "{faults,%d,[", st->cycle);
    for (i = 0; csp_fault_at(i, &ix, &modes, &truev); i++) {
	fprintf(f, "%s{\"", i ? "," : "");
	csp_dump_var_name(f, st, GLOBAL, INDEX(ix));
	fprintf(f, "\",[");
	for (m = 1, fm = 1; m < FAULT_NMODES; m++) {
	    if (modes & (1u << m)) {
		char w[24];
		csp_fault_word(ix, m, w, sizeof(w));
		fprintf(f, "%s\"%s\"", fm ? "" : ",", w);
		fm = 0;
	    }
	}
	fprintf(f, "],%ld}", (long)truev);
    }
    fprintf(f, "]}.\n");
    fflush(f);
}
#endif

void csp_dump_state(FILE* f, csp_rt_t* st, csp_lang_t lang)
{
    int i, q;
    int fo=1;

    switch(lang) {
    case ERLANG:
	fprintf(f, "{state,%d,[", st->cycle);
	break;
    case TEXT:
	fprintf(f, "%d:\n", st->cycle);
	break;
    }

    // global variables
    i = 0;
    while(i < st->ps.nd) {
	switch(decl(st,i,type)) {
	case DECL_MODULE:
	    // skip module decl (covered by objects)
	    i += decl(st, i, md_n) + 1;
	    break;
	case DECL_VARIABLE:
	    if (!nameless_local(st, i) &&
		csp_dump_var(f,st,"var","",0,i,fo,lang))
		fo = 0;
	    i++;
	    break;
	case DECL_BUFFER:
	    if (csp_dump_var(f,st,"var","",0,i,fo,lang)) fo = 0;
	    i++;
	    break;
	case DECL_FIELD:    // a #field: a bit-view into a buffer, reads like a value
	    if (csp_dump_var(f,st,"var","",0,i,fo,lang)) fo = 0;
	    i++;
	    break;
	case DECL_DIGITAL:
	    if (csp_dump_var(f,st,"digital","",0,i,fo,lang)) fo = 0;
	    i++;
	    break;
	case DECL_ANALOG:
	    if (csp_dump_var(f,st,"analog","",0,i,fo,lang)) fo = 0;
	    i++;
	    break;
	case DECL_TIMER:
	    if (csp_dump_var(f,st,"timer","",0,i,fo,lang)) fo = 0;
	    if (csp_dump_var(f,st,"var","[t0]",0,i+1,fo,lang)) fo = 0;
	    i += 2;
	    break;
	default:
	    i++;
	    break;
	}
    }

    for (q = 1; q <= st->ps.nq; q++) {
	if (csp_dump_object(f,st,q,fo,lang))
	    fo = 0;
    }
    dl_first = 0;

    switch(lang) {
    case ERLANG:
	fprintf(f, "%s", "]}.");
	break;
    case TEXT:
	break;
    }
    fputc('\n', f);
    fflush(f);	
}


void csp_dump_result(FILE* f, csp_rt_t* st, index_t x, csp_lang_t lang)
{
    // x is a cycle's last instruction index, not necessarily a value leaf; only
    // read it as a value when it maps into the (now actual-sized) leaf space.
    int valid = (x != BAD_INDEX) && (st_index(st, x) < (int)st->view_cap);

    switch(lang) {
    case ERLANG:
	fprintf(f, "{result,[{cycle,%d}", st->cycle);
#if defined(USE_STATISTICS) && (USE_STATISTICS==1)
	fprintf(f, ",{num_eval0,%d}", st->num_eval0);
#endif
	if (!valid)
	    fprintf(f, ",{value,undefined}");
	else
	    fprintf(f, ",{value,%d}", csp_ivalue(st, x));
#if defined(USE_STATISTICS) && (USE_STATISTICS==1)
	fprintf(stdout, ",{num_eval_rule,%d}", st->num_eval_rule);
	fprintf(stdout, ",{num_eval0,%d}", st->num_eval0);
#endif	
	fprintf(f, "]}.\n");
	break;
    case TEXT:
	if (!valid)
	    fprintf(stdout, "result=none\n");
	else
	    fprintf(stdout, "result=%d\n", csp_ivalue(st, x));
#if defined(USE_STATISTICS) && (USE_STATISTICS==1)
	fprintf(stdout, "num_eval_rule=%d\n", st->num_eval_rule);
	fprintf(stdout, "num_eval0=%d\n", st->num_eval0);
#endif	
	break;
    }
}

index_t csp_dump_decl(FILE* f, int lev, csp_rt_t* st, int i, char* eot)
{
    index_t ix = MAKE_INDEX(0,i);
    int vt = V_INTEGER;
    
    fprintf(f, "%s", indent(lev));
    switch(decl(st,i,type)) {
    case DECL_MODULE: {
	index_t n = decl(st, i, md_n);
	int j;
	fprintf(f, "{decl,%d,module,'%.*s',[\n", i, DNAME(st, ix));
	i++;
	for (j = 0; j <= n; j++) { // include 'end'
	    i = csp_dump_decl(f, lev+1, st, i, (j == n) ? "" : ",");
	}
	fprintf(f, "]}%s\n", eot);
	return i;
    }
    case DECL_END:
	fprintf(f, "{decl,%d,'end'}%s\n", i, eot);
	break;
    case DECL_STATES: {
	// A block, not a single name: `decl_name(st, ix)` would show slot 0 and
	// silently hide the other five. The number is what a rule's OP_INSTATE
	// compares against, so print both -- that is what makes this readable
	// when a `#in` gate does not match.
	int k, first = 1;

	fprintf(f, "{decl,%d,states,[", i);
	for (k = 0; k < CSP_STATES_PER_DECL; k++) {
	    sindex_t np = (sindex_t)csp_states_slot(st, (index_t)i, (index_t)k);
	    if (np == 0)
		continue;
	    if (!first) fputc(',', f);
	    first = 0;
	    fprintf(f, "{%d,\"%.*s\"}", lookup_state_pos(st, np),
		    (int)csp_str_len(st, np), ro_maybe_ptr(csp_str_at(st, np)));
	}
	fprintf(f, "]}%s\n", eot);
	break;
    }
    case DECL_OBJECT:
	fprintf(f, "{decl,%d,object,'%.*s','%.*s'}%s\n",
		i,
		DNAME(st, decl(st, i, mq_mx)),
		DNAME(st, ix), eot);
	break;
    case DECL_VARIABLE:
	vt = decl(st,i,vt);
	// `local` and `cont` are what make two declarations of the same TYPE
	// behave differently -- a local's leaf is single-buffered, a
	// continuation is an array element with no name -- so a dump that omits
	// them shows two identical lines for two different things. This dump is
	// for reading what the runtime actually holds; that is exactly when the
	// difference matters.
	fprintf(f, "{decl,%d,%s,\"%.*s\",[{size,%d},{dir,%s},{type,%s}%s,{init,",
		i,
		decl(st,i,local) ? "local" : "variable",
		DNAME(st, ix),
		GET_RES(decl(st,i,res)),
		ro_maybe_ptr(csp_fmt_pindir(decl(st,i,dir))),
		ro_maybe_ptr(csp_fmt_vtype(vt)),
		decl(st,i,cont) ? ",{cont,1}" : "");
	csp_fprint_value(f, st, vt, decl_init_v(vt, decl(st, i, va_init)));
	fprintf(f, "},{value,");
	csp_fprint_value(f, st, vt, csp_value(st, ix));
	fprintf(f, "}]}%s\n", eot);
	break;
    case DECL_CONSTANT:
	vt = decl(st,i,vt);	    
	fprintf(f, "{decl,%d,constant,\"%.*s\",[{size,%d},{type,%s},{init,",
		i,
		DNAME(st, ix),
		GET_RES(decl(st,i,res)),
		ro_maybe_ptr(csp_fmt_vtype(vt)));
	csp_fprint_value(f, st, vt, decl_init_v(vt, decl(st, i, cn_init)));
	fprintf(f, "},{value,");
	csp_fprint_value(f, st, vt, csp_value(st, ix));
	fprintf(f, "}]}%s\n", eot);	
	break;
    case DECL_DIGITAL:
	vt = decl(st,i,vt); // should be unsigned
	fprintf(f, "{decl,%d,digital,\"%.*s\",[{dir,%s},{pull,%s},{port,%d},{pin,%d}]}%s\n",
		i,
		DNAME(st, ix),
		ro_maybe_ptr(csp_fmt_pindir(decl(st,i,dir))),
		ro_maybe_ptr(csp_fmt_pull(st, i)),
		decl(st, i, di_port),decl(st, i, di_pin),
		eot);
	break;
    case DECL_ANALOG:
	vt = decl(st,i,vt);	    
	fprintf(f,"{decl,%d,analog,\"%.*s\",[{size,%d},{type,%s},{dir,%s},{pwm,%s},{port,%d},{pin,%d}]}%s\n",
	       i,
		DNAME(st, ix),
		GET_RES(decl(st,i,res)),
		ro_maybe_ptr(csp_fmt_vtype(vt)),
		ro_maybe_ptr(csp_fmt_pindir(decl(st,i,dir))),
		ro_maybe_ptr(csp_fmt_pwm(st, i)),
		decl(st, i, an_port), decl(st, i, an_pin),
		eot);
	break;
    case DECL_TIMER:
	vt = decl(st,i,vt);
	fprintf(f, "{decl,%d,timer,\"%.*s\",[{period,%d},{value,%d}]}%s\n",
		i,
		DNAME(st, ix),
		decl(st, i, tm_period),
		decl(st, i, tm_init),
		eot);
	break;
    case DECL_FIELD:
	vt = decl(st,i,vt);
	fprintf(f, "{decl,%d,can,\"%.*s\",[{size,%d},{type,%s},{endian,%s},{dir,%s},{id,16#%x},{bit,%d},{len,%d}]}%s\n",
		i,
		DNAME(st, ix),
		GET_RES(decl(st,i,res)),
		ro_maybe_ptr(csp_fmt_vtype(vt)),
		ro_maybe_ptr(csp_fmt_endian(decl(st, i, ca_endian))),
		ro_maybe_ptr(csp_fmt_pindir(decl(st,i,dir))),
		csp_ivalue(st, decl(st, i, ca_id)),
		decl(st, i, ca_bit),
		GET_FIELD_LEN(decl(st, i, ca_len)), eot);
	break;
    case DECL_BUFFER:
	vt = decl(st,i,vt);
	// {size,N} in BYTES, matching the source syntax (bf.nbytes).
	fprintf(f, "{decl,%d,buffer,\"%.*s\",[{size,%d},{type,%s},{transport,%d},{id,16#%x}]}%s\n",
		i,
		DNAME(st, ix),
		decl(st, i, bf_nbytes),
		ro_maybe_ptr(csp_fmt_vtype(vt)),
		decl(st, i, bf_transport),
		(decl(st, i, bf_transport) == TR_CAN)
		    ? (unsigned)csp_ivalue(st, decl(st, i, bf_id)) : 0u,
		eot);
	break;
    default:
	break;
    }
    return i+1;
}

// Dump all parsed structures in erlang term format, to
// simplify parser validation.

void csp_dump(FILE* f, csp_rt_t* st)
{
    int i;
    int n;

    i = 0;
    while(i < st->ps.nd) 
	i = csp_dump_decl(f, 0, st, i, ".");
    i = 0;
    while(i < st->ps.nn)
	i = csp_dump_instr(f, 0, st, i, ".");
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    if (st->reactive) {
	i = 0;
	while(i < st->ps.nd) 
	    i = csp_dump_rule(f, 0, st, i, ".");
    }
#endif
    fprintf(f, "{timer,[");
    for (i = 0; i < st->nt; i++) {
	if (i > 0) fputc(',', f);	
	csp_fprint_tag(f, st, csp_timer_at(st, i));
    }
    csp_ctx_reset(st);
    fprintf(f, "]}.\n");
    
    
    // One device list, printed as the two roles it is currently serving --
    // read off the DECLARED direction, which is what a listing should show. The
    // live direction can differ (a rule may have written .dir); /state answers
    // that question, this one answers what the program said.
    fprintf(f, "{input,[");
    for (i = 0, n = 0; i < st->nio; i++) {
	if (!(decl(st, INDEX(st->io[i]), dir) & DIR_IN)) continue;
	if (n++ > 0) fputc(',', f);
	csp_fprint_tag(f, st, csp_io_at(st, i));
    }
    csp_ctx_reset(st);
    fprintf(f, "]}.\n");

    fprintf(f, "{output,[");
    for (i = 0, n = 0; i < st->nio; i++) {
	if (!(decl(st, INDEX(st->io[i]), dir) & DIR_OUT)) continue;
	if (n++ > 0) fputc(',', f);
	csp_fprint_tag(f, st, csp_io_at(st, i));
    }
    csp_ctx_reset(st);
    fprintf(f, "]}.\n");

    fprintf(f, "{module,[");    
    for (i = 0; i < st->nm; i++) {
	if (i > 0) fputc(',', f);
	csp_fprint_tag(f, st, st->module[i]);
    }
    fprintf(f, "]}.\n");    

    // The strings, by handle: what an LI loads when the argument is text
    // (println("n=", N)), and what the names above were made from.
    fprintf(f, "{strings,[");
    {
	sindex_t h;
	for (h = 1; csp_str_ofs(st, h) < (sindex_t)st->ps.strp; h++) {
	    uint8_t len = csp_str_len(st, h), j;
	    if (h > 1) fputc(',', f);
	    fprintf(f, "{%u,\"", (unsigned)h);
	    for (j = 0; j < len; j++) {
		char c = (char)csp_str_char(st, h, j);
		if ((c == '"') || (c == '\\')) fputc('\\', f);
		fputc(c, f);
	    }
	    fprintf(f, "\"}");
	}
    }
    fprintf(f, "]}.\n");

    // The settings store: what the program's `>' lines set, by PATH --
    // `> in5.Flags = ...' is {"in5.Flags",0,5}. The declarations above carry
    // the source's values, and this dump is taken before the store is laid
    // over them, so without it a configuration file's lines were not here at
    // all. Strings are left out: their value is a handle, not text.
    fprintf(f, "{settings,[");
    {
	csp_setting_t sv;
	for (i = 0, n = 0; csp_settings_get(st, i, &sv); i++) {
	    if (sv.vt == V_STRING)
		continue;
	    if (n++ > 0) fputc(',', f);
	    fprintf(f, "{\"%.*s\",%u,%d}", sv.plen, sv.path, sv.part, (int)sv.val.i);
	}
    }
    fprintf(f, "]}.\n");

    // The rules the program switched off -- `#disable 3 5-7' in its text, or
    // since at the prompt. By number, as /list numbers them.
    fprintf(f, "{disabled,[");
    for (i = 0, n = 0; i < MAX_DIS_RULES; i++) {
	if (!bitset_tst(st->dis_rule, i)) continue;
	if (n++ > 0) fputc(',', f);
	fprintf(f, "%d", i + 1);
    }
    fprintf(f, "]}.\n");

    fprintf(f, "{object,[global");
    for (i = 0; i < st->ps.nq; i++) {
	int m = i+1;
	index_t ix = csp_object_decl(st, m);
	if ((ix == BAD_INDEX) || (m >= (int)st->obj_cap))
	    continue;              // declared, but not laid out yet
	fputc(',', f);
	fprintf(f, "{'%.*s',%d,",
		DNAME(st, decl(st, INDEX(ix), mq_mx)),
		st->offs[m]);
	csp_fprint_tag(f, st, ix);
	fprintf(f, "}");
    }
    fprintf(f, "]}.\n");
}

extern const op_entry_t op_table[];

// 
// const: it only LOOKS at the bytes, and one of its two callers now hands it a
// pointer that came through ro_maybe_ptr -- which is const, because what it
// points at is read-only in both address spaces.
static int maybe_unquoted_atom(const char* ptr, int len)
{
    int i;
    if (len <= 0)
	return 0;
    if (!islower(ptr[0])) return 0;
    i = 1;
    while((i < len) && isalnum(ptr[i]))
	i++;
    if (i == len)
	return 1;
    return 0;
}

// print tokens in erlang term format
void csp_dump_tokens(FILE* f, token_t* tv, int n)
{
    int i;
    fprintf(f, "[");
    for (i = 0; i < n; i++) {
	switch(tv[i].t) {
	case INT: fprintf(f,"%d,", tv[i].v.val.i); break;
	case FLT: fprint_fvalue(f, tv[i].v.val.f); fprintf(f,","); break;
	case STR: fprintf(f,"\"%.*s\",", tv[i].v.str.len, tv[i].v.str.ptr); break;
	case WORD:
	    if (maybe_unquoted_atom(tv[i].v.str.ptr, tv[i].v.str.len))
		fprintf(f,"%.*s,", tv[i].v.str.len, tv[i].v.str.ptr);
	    else
		fprintf(f,"'%.*s',", tv[i].v.str.len, tv[i].v.str.ptr);
	    break;
	default:
	    if (maybe_unquoted_atom(ro_maybe_ptr(ro_ptr(&tok_table[tv[i].t].name)),
			    (int)ro_byte(&tok_table[tv[i].t].namelen)))
		fprintf(f,"%.*s,", (int)ro_byte(&tok_table[tv[i].t].namelen),
			ro_maybe_ptr(ro_ptr(&tok_table[tv[i].t].name)));
	    else
		fprintf(f,"'%.*s',", (int)ro_byte(&tok_table[tv[i].t].namelen),
			ro_maybe_ptr(ro_ptr(&tok_table[tv[i].t].name)));
	    break;
	}
    }
    fprintf(f, "eol].\n");
    fflush(f);
}

// Dump str, decl and inst tables

const char* csp_cfmt_vtype(vtype_t vt)
{
    switch(vt) {
    case V_VOID: return "V_VOID";	
    case V_INTEGER: return "V_INTEGER";
    case V_UNSIGNED: return "V_UNSIGNED";	
    case V_FLOAT: return "V_FLOAT";
    case V_STRING: return "V_STRING";
    case V_INDEX: return "V_INDEX";
    case V_NUMBER: return "V_NUMBER";
    case V_ANY: return "V_ANY";	
    case V_TIMER: return "V_TIMER";	
    case V_DIGITAL: return "V_DIGITAL";
    case V_ANALOG: return "V_ANALOG";
    case V_FIELD: return "V_FIELD";
    case V_EDGE: return "V_EDGE";
    default: return "UNDEFINED";
    }
}

// A record as BYTES, with what it says as a comment on the same line.
//
// The image used to be written as a designated initializer on csp_decl_t --
// which meant the ROM format was whatever gcc's bit-field packer produced at
// emission time, and an image built by one compiler was not necessarily
// readable by another. utils/layout.terms owns the layout now, so the emitter
// writes the bytes it computed and nothing is left for a packer to decide.
//
// The readable form is not lost, it moved: a hex dump of an image is still
// reviewable line by line, which is the only reason anyone looked at the
// initializer form in the first place.
static void emit_rec(FILE* f, const void* rec, int n, const char* fmt, ...)
{
    const uint8_t* b = (const uint8_t*)rec;
    va_list ap;
    int i;

    // ONE brace: the record IS a byte array, so this initialises a row of
    // decl[N][8] directly. It was two while the type was a struct around the
    // array -- and getting that wrong does not fail, it builds a WRONG image
    // out of "excess elements in scalar initializer" warnings.
    fprintf(f, "  {");
    for (i = 0; i < n; i++)
	fprintf(f, "%s0x%02x", (i ? "," : ""), b[i]);
    fprintf(f, "},  /* ");
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, " */\n");
}

const char* csp_cfmt_dtype(decl_t dt)
{
    switch(dt) {
    case DECL_MODULE: return "DECL_MODULE";
    case DECL_END: return "DECL_END";	
    case DECL_OBJECT: return "DECL_OBJECT";
    case DECL_CONSTANT: return "DECL_CONSTANT";
    case DECL_VARIABLE: return "DECL_VARIABLE";
    case DECL_DIGITAL: return "DECL_DIGITAL";
    case DECL_ANALOG: return "DECL_ANALOG";
    case DECL_TIMER: return "DECL_TIMER";
    case DECL_FIELD: return "DECL_FIELD";
    case DECL_BUFFER: return "DECL_BUFFER";
    case DECL_VIEW: return "DECL_VIEW";
    case DECL_STATES: return "DECL_STATES";
    default: return "?";
    }
}

const char* csp_cfmt_endian(vendian_t et)
{
    switch(et) {
    case E_NATIVE: return "E_NATIVE";
    case E_LITTLE: return "E_LITTLE";
    case E_BIG: return "E_BIG";
    default: return "E_UNDEFINED";
    }
}

// dump C code 
// FIXME: struct version to check match when compile
void csp_dump_code(FILE* f, csp_rt_t* st, const csp_rom_meta_t* meta)
{
    int i;
    uint16_t crc_str_data = 0xFFFF;
    uint16_t crc_decl_data = 0xFFFF, crc_instr_data = 0xFFFF;
    uint16_t decl_mark_crc = 0, instr_mark_crc = 0;
    // Every symbol this file emits is <px>_something. One image format, told
    // apart from another only by the name it answers to -- see csp_rom_meta_t.
    const char* px = (meta && meta->prefix) ? meta->prefix : "rom";
    // Section lengths as emitted, and the offsets derived from them.
    unsigned n_str_b, n_decl_b, n_instr_b;
    unsigned n_str_packed;
    index_t  n_decl_real;
    unsigned n_idg = 1, n_ofs = 1, n_edg = 1;    // stubs unless -r bakes a graph
    uint32_t SP, o_str, o_decl, o_instr, o_idg, o_ofs, o_edg, img_size;
    uint32_t p_str, p_decl, p_instr, p_idg, p_ofs, p_edg;

    // Provenance banner: what this ROM is, where it came from, how big. The
    // counts are what actually goes into flash, so a glance at the top of rom.c
    // tells you the program AND its size without reading the tables.
    fprintf(f, "// Generated CandySpeak image (%s_*) -- do not edit.\n", px);
    if (meta) {
	if (meta->src)     fprintf(f, "//   source:  %s\n", meta->src);
	if (meta->src)     fprintf(f, "// modified:  %s\n", meta->modified);	
	if (meta->loaded) {
	    int k;
	    for (k = 0; k < meta->nloaded; k++)
		fprintf(f, "// %s %s\n", (k == 0) ? "  loaded: " : "          ",
			meta->loaded[k]);
	}
	if (meta->version) fprintf(f, "//   version: %s\n", meta->version);
	if (meta->date)    fprintf(f, "//   built:   %s\n", meta->date);
    }
    fprintf(f, "//   size:    %d instr, %d decl, %d str, %d states\n",
	    st->ps.nn, st->ps.nd, st->ps.strp, csp_num_states(st));
    fprintf(f, "\n");

    fprintf(f, "#include \"csp.h\"\n");
    // Compile-time reject: if this rom.c was generated for an older ROM format
    // than the csp.h it is now built against, fail the BUILD with a clear message
    // instead of flashing a firmware that rejects its own ROM at boot. The
    // runtime check (csp_load_rom) is the backstop for a corrupt or wrongly
    // matched flash image; this catches the far more common "forgot to
    // regenerate" at the earliest possible point.
    fprintf(f, "#if ROM_FORMAT_VERSION != %u\n", (unsigned)ROM_FORMAT_VERSION);
    fprintf(f, "#error \"%s.c is stale: generated for ROM format %u, "
	       "csp.h is newer -- regenerate with 'csp -C'\"\n",
	    px, (unsigned)ROM_FORMAT_VERSION);
    fprintf(f, "#endif\n");

    // Section byte lengths as EMITTED (trailers included), then the offsets.
    // The generator must compute these itself: crc_hdr covers them, and a CRC
    // cannot be taken over values only the C compiler knows. CSP_IMAGE_CHECK
    // below makes the compiler confirm every one of them.
    // The string section is EMPTY. Identifier text lives in DECL_SEGMENT runs in
    // the declaration section, and those are written out with everything else --
    // so the bytes are already in the image and a second flat copy would be both
    // redundant and a second thing to keep in step.
    //
    // It also keeps declaration INDICES intact. Dropping segments here and
    // packing the text into .str would renumber every declaration after them,
    // and an index is baked into instructions (and into mq.mx, ca.id): the image
    // would load and point at the wrong declarations.
    n_str_packed = 0;
    n_str_b   = n_str_packed + 3;             // just the sentinel + crc16
    // Declarations that are actually WRITTEN: string segments are skipped, so
    // ps.nd (which counts their slots) is not the number to size the section by.
    {
	index_t k;
	n_decl_real = 0;
	n_decl_real = st->ps.nd;
	(void)k;
    }
    n_decl_b  = n_decl_real + 1;              // + DECL_END_MARK
    n_instr_b = st->ps.nn + 1;                // + OP_END_MARK
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    if (st->reactive) {
	n_idg = st->ps.nd;
	n_ofs = st->ps.nd + 1;
	n_edg = st->es.ofs[st->ps.nd] ? st->es.ofs[st->ps.nd] : 1;
    }
#endif
    SP       = (uint32_t)sizeof(csp_sect_t);
    // Every section's data on a multiple of 16 (format 23): CSP_PAD16.
    o_str    = (uint32_t)sizeof(csp_image_header_t) + SP;
    p_str    = CSP_PAD16(o_str + n_str_b);
    o_decl   = o_str   + n_str_b     + p_str   + SP;
    p_decl   = CSP_PAD16(o_decl + n_decl_b * 8);
    o_instr  = o_decl  + n_decl_b*8  + p_decl  + SP;
    p_instr  = CSP_PAD16(o_instr + n_instr_b * 4);
    o_idg    = o_instr + n_instr_b*4 + p_instr + SP;
    p_idg    = CSP_PAD16(o_idg + n_idg * 2);
    o_ofs    = o_idg   + n_idg*2     + p_idg   + SP;
    p_ofs    = CSP_PAD16(o_ofs + n_ofs * 2);
    o_edg    = o_ofs   + n_ofs*2     + p_ofs   + SP;
    p_edg    = CSP_PAD4(2*n_edg);
    img_size = o_edg   + n_edg*2     + p_edg;

    fprintf(f, "\nCSP_IMAGE_TYPE(%s_image_t, %u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u);\n",
	    px, n_str_b, p_str, n_decl_b, p_decl, n_instr_b, p_instr,
	    n_idg, p_idg, n_ofs, p_ofs, n_edg, p_edg);
    fprintf(f, "CSP_IMAGE_CHECK(%s_image_t, %u,%u,%u,%u,%u,%u,%u);\n\n",
	    px, o_str, o_decl, o_instr, o_idg, o_ofs, o_edg, img_size);
    fprintf(f, "static const %s_image_t %s_image_data RODATA = {\n", px, px);

    // first dump string table
    // int, not char: matches the `extern const int rom_str_len` in csp_rt.c so
    // the read is 4-byte aligned (a char at an odd address read as int HardFaults
    // on Cortex-M0), and avoids signed-char overflow for tables > 127 bytes.
    // CRC over the string DATA (used for the header AND the self-CRC trailer).
    // Byte by byte through csp_str_byte, not over a flat buffer: RAM strings
    // live in DECL_SEGMENT runs in the declaration pool now, so there is no
    // contiguous block to hand a CRC. It also makes this correct when a ROM is
    // loaded -- csp_str_byte reads flash below rom_strp and segments above,
    // where the old `st->ram_str[i]` read RAM from index 0 either way.
    {
	crc_str_data = 0xFFFF;                // empty section
    }
    // 3 extra bytes: a 0xFF sentinel (never a valid length or ASCII char, so it
    // marks the section end for header-free recovery) + the 2-byte CRC. See
    // rom_scan_str.
    fprintf(f, "  .s_str = { { CSP_SECT_STR }, %u },\n  .str = {\n",
	    n_str_b + p_str);
    fprintf(f, "\n(char)0xff,%u,%u,", crc_str_data & 0xff, (crc_str_data >> 8) & 0xff);
    fprintf(f, "},\n");

    // Canonical CRC over the decl DATA (normalization mirrors the header note
    // below: zero the runtime-scratch fields the emitter does not write). Used
    // BOTH for the header's crc_decl and to seed the DECL_END_MARK self-CRC, so
    // the fold lives in one place.
    crc_decl_data = 0xFFFF;
    {
	index_t di;
	// Segments are not emitted, so they must not be folded either -- the
	// target's crc_decl is over what the image actually carries.
	for (di = 0; di < st->ps.nd; di++) {
	    csp_decl_t d;
	    // Normalise the runtime-scratch bits -- but NOT on a states block:
	    // is_mapped/bound/reg are bits 26..31, which that arm uses as the low
	    // six of name3. Zeroing them here folded a different third state than
	    // the one the image actually carries, and the target rejected its own
	    // decl section. Same aliasing that let `State = c` corrupt a name.
	    csp_load_decl(st, di, &d);
	    if (csp_decl_get_type(&d) != DECL_STATES) {
		csp_decl_set_is_mapped(&d, 0); csp_decl_set_reg(&d, 0);
	    }
	    if (csp_decl_get_type(&d) == DECL_TIMER) { csp_decl_set_tm_fired(&d, 0); csp_decl_set_tm_running(&d, 0); /* csp_decl_set_tm__res(&d, 0); */ }

	    crc_decl_data = csp_crc16(crc_decl_data, &d, sizeof(d), 0);
	}
    }
    // DECL_END_MARK self-CRC = over [data + this marker with crc zeroed], so the
    // section verifies without the header (rom_scan_end).
    {
	csp_decl_t dm = {0};
	csp_decl_set_type(&dm, DECL_END_MARK);
	decl_mark_crc = csp_crc16(crc_decl_data, &dm, sizeof(dm), 0);
    }

    // now dump declarations -- one extra entry: the DECL_END_MARK terminator.
    fprintf(f, "  .s_decl = { { CSP_SECT_DECL }, %u },\n  .decl = {\n",
	    n_decl_b * 8 + p_decl);
    for (i = 0; i < st->ps.nd; i++) {
	// A string SEGMENT never reaches an image. Its bytes are already in the
	// flat .str section above, and a ROM has no segments at all -- so both
	// the header and its payload are skipped here, and n_decl below counts
	// what is actually written.
	// csp_decl_t is a UNION whose every arm begins with DECL_COMMON, so the
	// common fields MUST be written inside the same arm designator as the
	// type-specific fields -- a trailing ".va={..}" would otherwise clobber
	// (zero) the common fields set before it (last union initializer wins).
	csp_decl_t dv;  // RAM decls grow down: use the accessor
	csp_decl_t* dp = &dv;
	char cmn[128];

	// NORMALISE FIRST, exactly as the CRC fold above does. The image is
	// written as BYTES now, so a runtime-scratch bit left set goes into the
	// file -- where the old designated-initializer form simply never named
	// those fields and they came out zero by omission. Four ROM tests failed
	// on that: the target folded its own decl section and got a different
	// number than the header carried.
	//
	// NOT on a states block: is_mapped/bound/reg are bits 26..31, which that
	// arm uses as the low six of name3.
	//
	// `bound` is NOT scratch: it is what makes `#variable X bind Buf[..]` a
	// window instead of a variable, and nothing at run time sets it. Cleared
	// here, a ROM listed the bind as `= <the window's bits>` and set the
	// variable up as a plain one (found by utils/csp_list against /list).
	csp_load_decl(st, i, &dv);
	if (csp_decl_get_type(dp) != DECL_STATES) {
	    csp_decl_set_is_mapped(dp, 0);
	    csp_decl_set_reg(dp, 0);
	}
	if (csp_decl_get_type(dp) == DECL_TIMER) {
	    csp_decl_set_tm_fired(dp, 0);
	    csp_decl_set_tm_running(dp, 0);
	    /* csp_decl_set_tm__res(dp, 0); */
	}

	// .cont and .local are EMITTED. Both are real data -- an array's length
	// is recovered by scanning for `cont`, and `local` decides whether a leaf
	// is evaluated by the prologue -- so dropping either would put the image
	// a bit away from the RAM the CRC was folded over AND silently unmake the
	// feature in a baked program.
	snprintf(cmn, sizeof(cmn),
		 ".type=%s,.cont=%u,.local=%u,.dir=%u,.name=%u,"
		 ".vt=%s,.res=%u",
		 csp_cfmt_dtype(csp_decl_get_type(dp)), csp_decl_get_cont(dp), csp_decl_get_local(dp),
		 csp_decl_get_dir(dp), csp_decl_get_name(dp), csp_cfmt_vtype(csp_decl_get_vt(dp)), csp_decl_get_res(dp));
	switch(csp_decl_get_type(dp)) {
	case DECL_MODULE:
	    emit_rec(f, dp, 8, ".md={%s,.n=%u,.ent=%u}",
		    cmn, csp_decl_get_md_n(dp), csp_decl_get_md_ent(dp));
	    break;
	case DECL_OBJECT:
	    emit_rec(f, dp, 8, ".mq={%s,.mx=%u,.m=%u}",
		    cmn, csp_decl_get_mq_mx(dp), csp_decl_get_mq_m(dp));
	    break;
	case DECL_VARIABLE:
	    emit_rec(f, dp, 8, ".va={%s,.init={.u=%u}}", cmn, csp_decl_get_va_init(dp).u);
	    break;
	case DECL_CONSTANT:
	    emit_rec(f, dp, 8, ".cn={%s,.init={.u=%u}}", cmn, csp_decl_get_cn_init(dp).u);
	    break;
	case DECL_DIGITAL:
	    // .irq with the rest, not conditionally: a field left out of the arm
	    // is a field baked as zero AND a crc_decl that no longer matches, the
	    // trap the buffer's nbytes and the view's ca both fell into.
	    emit_rec(f, dp, 8, ".di={%s,.pin=%u,.port=%u,.pullup=%u,.pulldown=%u"
		     ",.irq=%u,.soft=%u,.invert=%u}",
		    cmn, csp_decl_get_di_pin(dp), csp_decl_get_di_port(dp), csp_decl_get_di_pullup(dp), csp_decl_get_di_pulldown(dp),
		    csp_decl_get_di_irq(dp), csp_decl_get_di_soft(dp),
		    csp_decl_get_di_invert(dp));
	    break;
	case DECL_ANALOG:
	    emit_rec(f, dp, 8, ".an={%s,.pin=%u,.port=%u,.pwm=%u,.endian=%u"
		     ",.irq=%u,.soft=%u}",
		    cmn, csp_decl_get_an_pin(dp), csp_decl_get_an_port(dp), csp_decl_get_an_pwm(dp), csp_decl_get_an_endian(dp),
		    csp_decl_get_an_irq(dp), csp_decl_get_an_soft(dp));
	    break;
	case DECL_FIELD:
	case DECL_VIEW:
	    // A VIEW carries the same arm as a field: both are a bit window into
	    // a buffer, and ca holds the parent, the bit position and the length.
	    // It used to be emitted as common-fields-only ("synthetic"), which is
	    // true of how it is CREATED -- make_buf_view invents it for Buf[a..b]
	    // -- but not of what it stores. Dropping ca baked a view onto buffer
	    // 0 at bit 0 with length 1 AND made crc_decl mismatch, exactly as
	    // omitting nbytes once did for the buffer below.
	    emit_rec(f, dp, 8, ".ca={%s,.id=%u,.endian=%u,.bit=%u,.len=%u}",
		    cmn, csp_decl_get_ca_id(dp), csp_decl_get_ca_endian(dp), csp_decl_get_ca_bit(dp), csp_decl_get_ca_len(dp));
	    break;
	case DECL_TIMER:
	    emit_rec(f, dp, 8, ".tm={%s,.period=%u,.init=%u}",
		    cmn, (unsigned)csp_decl_get_tm_period(dp), csp_decl_get_tm_init(dp));
	    break;
	case DECL_BUFFER:
	    // The buffer's SIZE (nbytes) lives here, not in cmn.res -- omitting it
	    // baked a zero-length buffer AND made crc_decl mismatch (the fold sees
	    // the real nbytes, the emit wrote 0) -> "CRC mismatch in decl section".
	    emit_rec(f, dp, 8, ".bf={%s,.nbytes=%u,.transport=%u,.id=%u}",
		    cmn, csp_decl_get_bf_nbytes(dp), csp_decl_get_bf_transport(dp), csp_decl_get_bf_id(dp));
	    break;
	case DECL_STATES:
	    // NOT `cmn`, and not the default arm. A states block packs six name
	    // positions across the whole declaration, and DECL_COMMON's .vt and
	    // .res sit on top of name2 and name3 -- emitting them would overwrite
	    // two states with a type and a width. The section CRC is folded over
	    // the raw bytes, so an image written through the wrong arm fails its
	    // own check at boot (or, worse, loads with two states quietly wrong).
	    emit_rec(f, dp, 8, ".sn={.type=%s,.cont=%u,.local=%u,.dir=%u,"
		     ".name=%u,.name2=%u,.name3=%u,"
		     ".name4=%u,.name5=%u,.name6=%u}",
		    csp_cfmt_dtype(csp_decl_get_type(dp)), csp_decl_get_cont(dp), csp_decl_get_local(dp), csp_decl_get_dir(dp),
		    csp_decl_get_sn_names(dp, 0), csp_decl_get_sn_names(dp, 1),
		    csp_decl_get_sn_names(dp, 2), csp_decl_get_sn_names(dp, 3),
		    csp_decl_get_sn_names(dp, 4), csp_decl_get_sn_names(dp, 5));
	    break;
	case DECL_END:    // common fields only (anonymous union arm)
	case DECL_IN:
	case DECL_NONE:
	default:
	    emit_rec(f, dp, 8, "%s", cmn);
	    break;
	}
    }
    {
	// The terminator is BUILT, not written out as a literal: it goes through
	// the same layout description as every record above it, so there is no
	// second place that decides where a crc lands.
	csp_decl_t em;

	memset(&em, 0, sizeof(em));
	csp_decl_set_type(&em, DECL_END_MARK);
	csp_decl_set_em_crc(&em, decl_mark_crc);
	emit_rec(f, &em, 8, ".em={.type=DECL_END_MARK,.crc=%u,._res=0}",
		 decl_mark_crc);
    }
    fprintf(f, "  },\n");

    // Instruction section CRC + OP_END_MARK self-CRC (no canonicalization -- the
    // emitted instrs are byte-for-byte st->ram_instr).
    crc_instr_data = csp_crc16(0xFFFF, st->ram_instr,
			       (size_t)st->ps.nn * sizeof(csp_instr_t), 0);
    {
	csp_instr_t im = {0};
	csp_instr_set_op(&im, OP_END_MARK);
	instr_mark_crc = csp_crc16(crc_instr_data, &im, sizeof(im), 0);
    }

    // and then dump instructions -- one extra entry: the OP_END_MARK terminator.
    fprintf(f, "  .s_instr = { { CSP_SECT_INSTR }, %u },\n  .instr = {\n",
	    n_instr_b * 4 + p_instr);
    for (i = 0; i < st->ps.nn; i++) {
	// csp_instr_t is a UNION whose every arm begins with INSTR_COMMON (op),
	// so .op MUST be written inside the same arm designator -- a leading
	// ".op=..,.m={..}" would let the .m arm clobber (zero) op to OP_NOP.
	csp_instr_t* ip = &st->ram_instr[i];
	char op[24];
	snprintf(op, sizeof(op), ".op=OP_%s", ro_maybe_ptr(csp_opcode_name(csp_instr_get_op(ip))));
	switch(csp_instr_get_op(ip)) {
	    // A string segment: header, then its payload as raw words. The
	    // payload is identifier TEXT, so it is written byte-exact -- no arm
	    // designator, because it is not an instruction and has no fields.
	    //
	    // Instructions grow up in RAM and a ROM image is an ascending array,
	    // so the slots go out in order and the bytes land the same way in
	    // flash. (Declarations grow down and would have needed reversing.)
	case OP_SEGMENT: {
	    unsigned nsl = csp_instr_get_sg_num(ip), k;
	    emit_rec(f, ip, 4, ".sg={%s,.num=%u,.used=%u}",
		    op, nsl, (unsigned)csp_instr_get_sg_used(ip));
	    for (k = 1; k <= nsl; k++) {
		const unsigned char* b =
		    (const unsigned char*)csp_seg_slot(st, (index_t)i, k);
		unsigned q;
		// A segment payload is identifier TEXT, so print it as text:
		// 'L','e','d' reads at a glance where 0x4c,0x65,0x64 does not.
		// Anything unprintable -- and the quote and backslash, which
		// would need escaping to no purpose -- stays hex.
		fprintf(f, "  {");
		for (q = 0; q < sizeof(csp_instr_t); q++) {
		    int c = b[q];
		    if (q)
			fprintf(f, ",");
		    if (isprint(c) && (c != '\'') && (c != '\\'))
			fprintf(f, "'%c'", c);
		    else
			fprintf(f, "0x%02x", c);
		}
		fprintf(f, "},  /* segment payload */\n");
	    }
	    i += nsl;                    // the loop's i++ steps past the header
	    continue;
	}
	    // FIXME: OP_ENTER/OP_LEAVE could share format?
	case OP_ENTER:
	    emit_rec(f, ip, 4, ".e={%s,.num=%u,.mx=%u}", op, csp_instr_get_e_num(ip), csp_instr_get_e_mx(ip));
	    break;
	case OP_LEAVE:
	    emit_rec(f, ip, 4, ".v={%s,.num=%u,.mx=%u}", op, csp_instr_get_v_num(ip), csp_instr_get_v_mx(ip));
	    break;
	case OP_NEW:
	    emit_rec(f, ip, 4, ".n={%s,.obj=%u}", op, csp_instr_get_n_obj(ip));
	    break;
	case OP_LI:
	case OP_LIU:
	case OP_LIH:
	case OP_ARG:
	    emit_rec(f, ip, 4, ".i={%s,.x=%u,.imm=%d}", op, csp_instr_get_i_x(ip), csp_instr_get_i_imm(ip));
	    break;
	case OP_LIFH:
	    emit_rec(f, ip, 4, ".i={%s,.x=%u,.lz=%u,.imm=%d}", op, csp_instr_get_i_x(ip),
		     csp_instr_get_i_lz(ip), csp_instr_get_i_imm(ip));
	    break;
	case OP_ST:
	case OP_STIMP:
	case OP_CHG:
	case OP_TMO:
	case OP_LD:
	case OP_STP:
	case OP_LDP:
	    // .y goes out for the plain forms too. It carries a part index only for
	    // STP/LDP, but the section CRC is folded over the RAW instruction words,
	    // so a field the emitter drops has to be zero in RAM or the image fails
	    // its own check at boot. Emitting the whole arm is what makes the image
	    // byte-for-byte st->ram_instr, which is what the CRC assumes.
	    emit_rec(f, ip, 4, ".m={%s,.x=%u,.mem=%u,.y=%u}",
		    op, csp_instr_get_m_x(ip), csp_instr_get_m_mem(ip), csp_instr_get_m_y(ip));
	    break;
	case OP_STI:	    
	    emit_rec(f, ip, 4, ".mi={%s,.x=%u,.mem=%u,.imm=%d}",
		    op, csp_instr_get_mi_x(ip), csp_instr_get_mi_mem(ip), csp_instr_get_mi_imm(ip));
	    break;
	case OP_CALL:
	    emit_rec(f, ip, 4, ".f={%s,.x=%u,.idx=%u,.usr=%u,.avt=0x%04x}",
		    op, csp_instr_get_f_x(ip), csp_instr_get_f_idx(ip), csp_instr_get_f_usr(ip), csp_instr_get_f_avt(ip));
	    break;
	case OP_NEXT:
	    emit_rec(f, ip, 4, ".x={%s,.x=%u}", op, csp_instr_get_x_x(ip));
	    break;
	case OP_SETO:
	    // Its own arm, not the ALU default: obj is 16 bits and the default
	    // would write it as x/y/z (4 bits each). Objects 1..15 happen to come
	    // out right through .a.x, which is exactly the kind of coincidence
	    // that holds until a program has sixteen of them.
	    emit_rec(f, ip, 4, ".o={%s,.obj=%u}", op, csp_instr_get_o_obj(ip));
	    break;
	case OP_SETOX:
	    // Its own arm for the opposite reason to OP_SETO: the ALU default
	    // would write x/y/z and drop len and stride entirely, which is the
	    // same shape as the three CRC mismatches this project has had -- a
	    // payload the generic arm does not carry. len is the bounds check, so
	    // dropping it would also have turned every array access unchecked.
	    // .bits too: without it a ROM image's `Frame[BytePos]` would move
	    // the declaration base instead of the byte.
	    emit_rec(f, ip, 4, ".ox={%s,.bits=%u,.x=%u,.len=%u,.stride=%u}",
		    op, csp_instr_get_ox_bits(ip), csp_instr_get_ox_x(ip),
		    csp_instr_get_ox_len(ip), csp_instr_get_ox_stride(ip));
	    break;
	case OP_NINSTATE:
	case OP_INSTATE:
	    // .implicit marks the auto NORMAL+ wrap around a bare top-level rule.
	    // Dropped here it did more than break the CRC: a listing off a ROM would
	    // have grown an `#in NORMAL ... #end` around rules the user wrote bare.
	    emit_rec(f, ip, 4, ".in={%s,.x=%u,.imm=%d,.nxt=%d,.implicit=%u}",
		    op, csp_instr_get_in_x(ip), csp_instr_get_in_imm(ip), csp_instr_get_in_nxt(ip), csp_instr_get_in_implicit(ip));
	    break;
	case OP_RULE:
	    emit_rec(f, ip, 4, ".r={%s,.cnd=%u,.nxt=%d,.implicit=%u}",
		    op, csp_instr_get_r_cnd(ip), csp_instr_get_r_nxt(ip), csp_instr_get_r_implicit(ip));
	    break;
	default: // two/three-address-instruction
	    // All three registers regardless of arity, and both flags: the unused
	    // ones are zero in RAM, and naming them keeps the emitted word equal
	    // to the folded one. .u is the unsigned flag -- drop it and `#variable
	    // Pi unsigned` / `Pi % 10` comes out of the image dividing SIGNED.
	    // .swap says `>` was mirrored; drop it and the image still COMPUTES
	    // correctly (the runtime never reads it) but lists `b < a` where the
	    // source said `a > b`. Either omission also fails the section CRC at
	    // boot, which is the loud half of the same mistake.
	    emit_rec(f, ip, 4, ".a={%s,.x=%u,.y=%u,.z=%u,.u=%u,.swap=%u}",
		    op, csp_instr_get_a_x(ip), csp_instr_get_a_y(ip), csp_instr_get_a_z(ip), csp_instr_get_a_u(ip), csp_instr_get_a_swap(ip));
	    break;
	}
    }
    {
	csp_instr_t em;

	memset(&em, 0, sizeof(em));
	csp_instr_set_op(&em, OP_END_MARK);
	csp_instr_set_em_crc(&em, instr_mark_crc);
	emit_rec(f, &em, 4, ".em={.op=OP_END_MARK,.crc=%u,._res=0}",
		 instr_mark_crc);
    }
    fprintf(f, "  },\n");

    // Reactive dependency graph: maps each ROM decl -> the ROM rules that read
    // it, so firmware runs reactively without rebuilding its graph in RAM
    // (compiled with -r). Indices match the ROM segment 1:1 (compiled at base
    // 0). The three sections are ALWAYS present -- the image type has a slot for
    // each -- with n_edg=0 and stub arrays when there is no graph.
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    if (st->reactive) {
	int nd = st->ps.nd;
	int nedg = st->es.ofs[nd];
	fprintf(f, "  .s_idg = { { CSP_SECT_IDG }, %u },\n  .idg = {",
		n_idg*2 + p_idg);
	for (i = 0; i < nd; i++) fprintf(f, "%u,", st->es.idg[i]);
	fprintf(f, "},\n");
	fprintf(f, "  .s_ofs = { { CSP_SECT_OFS }, %u },\n  .ofs = {",
		n_ofs*2 + p_ofs);
	for (i = 0; i <= nd; i++) fprintf(f, "%u,", st->es.ofs[i]);
	fprintf(f, "},\n");
	fprintf(f, "  .s_edg = { { CSP_SECT_EDG }, %u },\n  .edg = {",
		n_edg*2 + p_edg);
	for (i = 0; i < nedg; i++) fprintf(f, "%u,", st->es.edg[i]);
	if (!nedg) fprintf(f, "0");   // avoid a zero-length array
	fprintf(f, "},\n");
    }
    else
#endif
    {
	// No graph: stub sections (all reads gated by n_edg == 0).
	fprintf(f, "  .s_idg = { { CSP_SECT_IDG }, %u },\n  .idg = {0},\n",
		n_idg*2 + p_idg);
	fprintf(f, "  .s_ofs = { { CSP_SECT_OFS }, %u },\n  .ofs = {0},\n",
		n_ofs*2 + p_ofs);
	fprintf(f, "  .s_edg = { { CSP_SECT_EDG }, %u },\n  .edg = {0},\n",
		n_edg*2 + p_edg);
    }

    // (No state section as of v10: a state is a DECL_STATES declaration and went
    // out with the declarations above, under crc_decl.)

    // The image header LAST: counts + per-section CRCs, so csp_load_rom can
    // reject a stale or corrupt generate and name the bad section. Each section
    // CRC folds the SAME bytes this file emits, byte-for-byte what a
    // little-endian target reads back (see rom_verify). crc_hdr covers the whole
    // header up to itself.
    {
	csp_image_header_t h;
	int nedg = 0;
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
	if (st->reactive) nedg = st->es.ofs[st->ps.nd];
#endif
	h.version = ROM_FORMAT_VERSION;
	// n_str is 0: the string SECTION is empty. Identifier text travels in the
	// declaration section, as DECL_SEGMENT runs, and how much of it is used
	// is read back from the last segment's `used` -- so the header does not
	// carry a length for bytes it does not hold.
	h.n_str = 0; h.n_decl = st->ps.nd; h.n_instr = st->ps.nn;
	h.n_edg = nedg;

	// crc over the str/decl/instr DATA -- precomputed above (same folds that
	// seed the section self-CRCs), so header and section never disagree.
	h.crc_str = crc_str_data;
	h.crc_decl = crc_decl_data;
	h.crc_instr = crc_instr_data;
	// Graph CRC folds the same three arrays rom_verify reads back, in the same
	// order and with the same sizes the emission above used: idg[nd], ofs[nd+1],
	// edg[nedg]. Only when a graph exists (nedg > 0); else baked 0 and skipped.
	h.crc_graph = 0;
	// Guarded like the emission above: idg/ofs/edg are not MEMBERS of
	// csp_estate_t without SUPPORT_REACTIVE, so `nedg > 0` being false is
	// not enough -- this has to compile, and it did not.
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
	if (nedg > 0) {
	    h.crc_graph = csp_crc16(0xFFFF, st->es.idg,
				    (size_t)st->ps.nd * sizeof(index_t), 0);
	    h.crc_graph = csp_crc16(h.crc_graph, st->es.ofs,
				    (size_t)(st->ps.nd + 1) * sizeof(index_t), 0);
	    h.crc_graph = csp_crc16(h.crc_graph, st->es.edg,
				    (size_t)nedg * sizeof(index_t), 0);
	}
#endif
	h.crc_hdr = csp_crc16(0xFFFF, &h, sizeof(h) - sizeof(uint16_t), 0);

	h.magic[0] = CSP_IMAGE_MAGIC0; h.magic[1] = CSP_IMAGE_MAGIC1;
	h.magic[2] = CSP_IMAGE_MAGIC2; h.magic[3] = CSP_IMAGE_MAGIC3;
	h.size = img_size;
	h.role = (meta && meta->role) ? meta->role : CSP_ROLE_ROM;
	h.flags = CSP_IMG_FLAGS;
	h.generation = (meta) ? meta->generation : 0;
	h.ofs_str = o_str;   h.ofs_decl = o_decl; h.ofs_instr = o_instr;
	h.ofs_idg = o_idg;   h.ofs_ofs = o_ofs;   h.ofs_edg = o_edg;
	// LAST, and over every byte above it -- magic, size, role, generation,
	// counts, section CRCs AND the offsets. Computed after all of them.
	h.crc_hdr = csp_crc16(0xFFFF, &h, sizeof(h) - sizeof(uint16_t), 0);

	// Designated initializers may appear in any order, so the header is
	// emitted last (it needs every section CRC) but lands first in the object.
	fprintf(f, "  .hdr = {\n"
		   "    .magic = { CSP_IMAGE_MAGIC0, CSP_IMAGE_MAGIC1,"
		   " CSP_IMAGE_MAGIC2, CSP_IMAGE_MAGIC3 },\n"
		   "    .size=%u, .version=%u, .role=%u, .flags=%u,"
		   " .generation=%u,\n"
		   "    .n_str=%u, .n_decl=%u, .n_instr=%u, .n_edg=%u,\n"
		   "    .crc_str=%u, .crc_decl=%u, .crc_instr=%u,"
		   " .crc_graph=%u,\n"
		   "    .ofs_str=%u, .ofs_decl=%u, .ofs_instr=%u,"
		   " .ofs_idg=%u,\n"
		   "    .ofs_ofs=%u, .ofs_edg=%u,\n"
		   "    .crc_hdr=%u }\n};\n",
		h.size, h.version, h.role, h.flags, h.generation,
		h.n_str, h.n_decl, h.n_instr, h.n_edg,
		h.crc_str, h.crc_decl, h.crc_instr, h.crc_graph,
		h.ofs_str, h.ofs_decl, h.ofs_instr, h.ofs_idg,
		h.ofs_ofs, h.ofs_edg, h.crc_hdr);

	// The handle the runtime takes: just the base. It never names the image's
	// struct type -- that type is generated per program -- it works in offsets
	// from here.
	fprintf(f, "const csp_image_ref_t %s_image RODATA = "
		   "{ (const uint8_t*)&%s_image_data };\n", px, px);
	// Announce it to the linker, so a firmware carrying several images can
	// enumerate them without knowing any of their names.
	fprintf(f, "CSP_REGISTER_IMAGE(%s_image_data);\n", px);
    }
}






