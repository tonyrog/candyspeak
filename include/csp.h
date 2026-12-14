#ifndef __CSP_H__
#define __CSP_H__

#include <stdint.h>
#include <stdlib.h>
#include <stddef.h>   // offsetof, used by CSP_IMAGE_CHECK
#include <string.h>

#include "csp_config.h"
#include "csp_line.h"
// Prevent inlining of large parse functions to reduce code size
#ifdef __GNUC__
#define NOINLINE __attribute__((noinline))
#else
#define NOINLINE
#endif

#ifndef EXTERN_C_BEGIN
#define EXTERN_C_BEGIN  extern "C" {
#define EXTERN_C_END    }
#endif

#ifdef __cplusplus
EXTERN_C_BEGIN
#endif

#ifdef DEBUG
#include <stdio.h>
extern int debug;
#define DBG(...) do { \
	if (debug) printf(__VA_ARGS__);		\
    } while(0)
#else
#define DBG(...)
#endif


#define PACKED __attribute__((packed))

// an index has the following structure
// obj:4, index:12   // declaration object
//
// obj is current object 0 = global, cur = 2^OBJ_BITS-1 or the actual obj index
// tag is TAG_DECL (offs[m]+st->decl[index])
// 

typedef uint16_t index_t;  // sizeof type >= INDEX_BITS
typedef uint8_t  reg_t;    // at most 256 registers
typedef unsigned bool_t;

#define PORT_BITS 4   // port 0..15    mega is 11 ports, with 8 pins each
#define PIN_BITS  7   // pin  0..127

// A definition that may have no user in this translation unit and is not a
// mistake: a generated word the bytecode reaches and the C does not.
#if defined(__GNUC__)
#define CSP_UNUSED __attribute__((unused))
#else
#define CSP_UNUSED
#endif

#if defined(__AVR__)
#include <avr/pgmspace.h>
#define RODATA          PROGMEM
#define ro_byte(p)      pgm_read_byte((p))
#define ro_word(p)      pgm_read_word((p))
#define ro_dword(p)     pgm_read_dword((p))
#define ro_ptr(p)       (void *)pgm_read_word((p))
#define ro_memcmp(a,b,n) memcmp_P((a), (b), (n))
#define ro_memcpy(d,s,n) memcpy_P((d), (s), (n))
// The name buffer stays per-target: it is RAM, it appears in no struct that
// travels, and a program compiled on the host runs from an image on a board with
// a much smaller one. On a 2K part this is the difference between fitting and
// not. OBJ_BITS used to be per-target too -- see the note at its definition for
// why it cannot be.
#define CSP_STR_BYTES  128
#else
#define RODATA

#if defined(CSP_RO_POISON)
// A SECOND ADDRESS SPACE FOR THE HOST, so a read that should have gone through
// an ro_ accessor faults here instead of quietly working -- and being wrong only
// on AVR, where nobody looks until a board will not boot.
//
// How it is built (port/csp_linux.c has the other half, utils/ro_ld.sh the
// linker fragment):
//
//   1. ld gathers the CORE objects' .rodata into its own page-aligned section
//      `csp_ro`. By OBJECT FILE, so nothing has to be annotated -- a table that
//      forgot its RODATA marker is covered too, which is the whole point.
//   2. At startup csp_ro_init() mmaps a copy, then mprotect(PROT_NONE)s the
//      original. The bytes now live somewhere the code does not name.
//   3. ro_* adds the delta. A plain `err_tab[i]` does not, and takes SIGSEGV.
//
// The delta is computed at run time rather than by the linker, because Linux
// loads at p_vaddr and ignores p_paddr -- an LMA/VMA split, which is how this
// works on bare metal, does nothing in a hosted process. Computing it at startup
// survives ASLR as a bonus.
//
// RANGE-CHECKED, and it has to be: ro_memcmp is called BOTH ways round --
// ro_memcmp(s->ptr, s_low, 3) has RAM first, ro_memcmp(hdr.magic, MAGIC, 4) has
// RAM first too, and on AVR the PROGMEM side is the second argument while other
// accessors take the first. Translating a pointer that is not in the section
// would corrupt the RAM side. So the test is on the ADDRESS, not on the
// argument position: outside the section, the pointer passes through unchanged.
//
// One compare per read, in a build that exists to find bugs. Not shipped.
extern const char* csp_ro_lo;      /* section bounds, set by csp_ro_init */
extern const char* csp_ro_hi;
extern long        csp_ro_delta;   /* shadow - original */

static inline const void* csp_ro_real(const void* p)
{
    const char* c = (const char*)p;
    return ((c >= csp_ro_lo) && (c < csp_ro_hi))
	? (const void*)(c + csp_ro_delta) : p;
}

#define ro_byte(p)      (*(const uint8_t*)csp_ro_real(p))
#define ro_word(p)      (*(const uint16_t*)csp_ro_real(p))
#define ro_dword(p)     (*(const uint32_t*)csp_ro_real(p))
#define ro_ptr(p)       (*((const void* const*)csp_ro_real(p)))
#define ro_memcmp(a,b,n) memcmp(csp_ro_real(a), csp_ro_real(b), (n))
#define ro_memcpy(d,s,n) memcpy((d), csp_ro_real(s), (n))

// An address the ORDINARY machinery can read.
//
// For the places that must hand a plain pointer to something else instead of
// walking it a byte at a time -- fprintf("%s", ...), a libc string function --
// and where doing it a byte at a time would mean reimplementing printf. Under
// the poison it hands back the shadow; otherwise the pointer itself.
//
// Safe to apply to ANY pointer: the translation is range-checked, so one that
// is not in the section comes back unchanged. That is what makes it usable at a
// call site where the argument is sometimes RODATA and sometimes RAM.
//
// HOST ONLY, and deliberately undefined on a board: there is no shadow there
// and a flash pointer cannot be made readable by arithmetic. A use that reaches
// a target is a compile error, which is the point -- on AVR the answer is
// ro_byte in a loop, not a converted pointer.
#define ro_maybe_ptr(p) ((const char*)csp_ro_real(p))

#else
#define ro_byte(p)      (*(p))
#define ro_word(p)      (*(p))
#define ro_dword(p)     (*(p))
#define ro_ptr(p)       (*((const void**)(p)))
#define ro_memcmp(a,b,n) memcmp((a), (b), (n))
#define ro_memcpy(d,s,n) memcpy((d), (s), (n))
#define ro_maybe_ptr(p) ((const char*)(p))   /* see the poisoned branch above */
#endif  /* CSP_RO_POISON */
// BYTES, not a bit width. It was `1 << STRING_BITS` because a name field held a
// byte OFFSET into this buffer, so its size and the format ceiling were the same
// number and had to be a power of two. A name is a HANDLE now -- the Nth string
// -- so the format caps how MANY names there are (MAX_NAMEIDS) and this caps how
// many BYTES they take, independently. Nothing indexes it with a bit field any
// more, so it can be whatever a board actually has room for.
//
// Overridable without editing this header:
//   make csp CFLAGS_EXTRA=-DCSP_STR_BYTES=8000
//
// `-m` does not move it: it is not part of the arena. See the note at ram_str.
//
// 4 KB on the host, which is room for all 512 names at any length real programs
// use. A target gets 512: it runs an image whose names are already in flash, and
// this buffer only holds what the REPL adds at run time.
#ifndef CSP_STR_BYTES
#if defined(ARDUINO) || defined(CSP_SMALL_TARGET)
#define CSP_STR_BYTES  512
#else
#define CSP_STR_BYTES  4096
#endif
#endif
#endif

// OBJ_BITS is 1, and that is not a tuning knob any more -- it is a SELECTOR.
//
// An encoded index (index_t, 16 bits) is  sel:1 | index:15  where sel picks the
// base the index is relative to:
//
//   GLOBAL  (0)   base 0          -- a top-level declaration
//   CURRENT (1)   base st->cbase  -- a member of the object being executed
//
// It used to be obj:5 | index:11, where obj was a real object number: 0 global,
// 31 (CURRENT) "my own", and 1..30 a NAMED object (`safe.State`). Only that
// third case needed more than one bit, it is emitted from three places in the
// compiler, and it made EVERY memory instruction pay four bits for it. It now
// costs one OP_SETO instruction at the reference instead, which buys:
//
//   - objects bounded by RAM instead of by 32
//   - 32768 indices instead of 2048, globally and per object
//   - offs[] as the object->base table only, no longer indexed by an encoding
//
// and, mainly, it takes the width OUT of the image format. It used to reach
// into the bytes of a ROM in three separate ways -- INDEX_BITS is the width of
// csp_instr_mem_t.mem, csp_instr_memi_t.mem, csp_field_t.id and
// csp_buffer_t.id; CURRENT is baked into every module-local reference; and
// csp_decl_t's mq arm had an OBJ_BITS-wide member. With 3 on AVR and 5 on the
// host, the generator CRC'd bytes the target laid out differently, and an image
// built on the host was rejected on AVR as corrupt -- while running correctly,
// because CURRENT truncated back to the right value. The only clue was a
// -Woverflow warning that the Arduino build (-w) hid.
//
// Do not "tune" this. A different value is a different image format.
#define OBJ_BITS     1

// rom-aware scalar reads: on the host both branches are identical (ro_*==plain);
// on AVR the rom branch uses PROGMEM. One code path serves RAM and ROM tables.
static inline uint8_t rd8(const void* p, int rom)
{
    return rom ? ro_byte((const uint8_t*)p): *(const uint8_t*)p;
}

static inline uint16_t rd16(const void* p, int rom)
{
    return rom ? ro_word((const uint16_t*)p): *(const uint16_t*)p;
}

static inline void* rdvp(const void* p, int rom)
{
    void* v;
#if defined(__AVR__)
    if (rom)
	return ro_ptr((void* const*)p);   // PROGMEM: byte-wise read
#endif
    // fn sits at a misaligned offset in the PACKED csp_func_t table; a direct
    // deref HardFaults on Cortex-M0 (no unaligned access). memcpy is byte-wise
    // and alignment-safe -- and the compiler folds it to a plain load where the
    // address happens to be aligned.
    memcpy((void*) &v, p, sizeof(v)); return v;
}

// Shared by every target: nothing is dimensioned from these any more, so a wider
// index costs no RAM. They are pure ceilings on how many decls/instructions can
// be addressed -- what actually binds is the CSP_CODE_BUDGET byte pool (mem_fits)
// and, for the reactive tables, the rule count (they key on a rule ordinal, not a
// raw ip). The last holdout was csp_csr's index_t wr[MAX_DECLS] stack array,
// which now lives in the idg block sized to the actual decl count.
// DECL_BITS is what is LEFT of index_t after the 1-bit selector, so an index is
// relative to a base and 15 bits is the ceiling on globals AND on members per
// object -- not on the two together. It was 11 while obj took the other five.
#define DECL_BITS    15
// 15, not 11. This is NOT an encoding width -- nothing declares a bit field with
// it, it only sizes MAX_INSTRS. What actually bounds the stream are the relative
// offsets instructions carry, and they are all wider or bound something smaller:
//
//   rule.nxt      signed 15   a rule body,     +-16383
//   instate.nxt   signed 13   an #in block,    +-4095
//   enter.num     10          a module body,   1023
//
// The one absolute index was OP_NEW's `ent`, and it silently truncated any
// module past 1023 until it was taken out (see csp_instr_new_t). With that gone
// nothing in the encoding cares how long the stream is, and identifier text
// shares it now -- so the ceiling had to stop being the tightest thing in sight.
#define INSTR_BITS   15

// Width of a decl's `name` field: a string HANDLE, which is an ID -- handle N
// names the Nth string in the table, ROM and RAM together. So this caps how
// MANY names a program may have, and nothing about how long they are.
//
// It used to be a byte POSITION (hence the old name, NAMEPOS_BITS), which made
// the same 9 bits cap the total LENGTH of every identifier at 512 bytes -- a
// wall a single module with long #param names could hit. The two limits are
// separate now: this one, and the string buffer for the bytes.
//
// It also used to reuse STRING_BITS, which is a RAM budget (7 on AVR = a
// 128-byte ram_str). That coupling was a bug in its own right: with a ROM
// string table of 130 bytes the very first RAM decl name landed at position 131
// and a 7-bit field truncated it to garbage.
//
// EIGHT, not nine: a name id is then a WHOLE BYTE, DECL_HEADER is exactly two,
// and a states block's six slots are six bytes -- csp_states_name becomes b[1+k]
// instead of a shift and a mask across a boundary. Nine bits fit the record and
// nothing else: every one of them straddled.
//
// The ceiling is 256 names until extension ids exist, which is BELOW what the
// larger examples want (cpx_ball2 wants 272). That is the deliberate order:
// take the byte layout first, then add the extension, rather than carry a field
// that fits nowhere in order to postpone both. new_string refuses a handle that
// will not fit rather than truncating it (ERR_STRING_SPACE).
#define NAMEID_BITS 8
#define MAX_NAMEIDS (1u << NAMEID_BITS)   // handles 1..MAX_NAMEIDS-1; 0 = no name

// Format version of a generated ROM (rom.c). Baked in by `csp -C` as rom_version
// and checked by csp_load_rom at boot. Bump it whenever the ROM layout changes
// in a way an old generate could not survive: csp_decl_t / csp_instr_t bitfield
// widths, the rom_* symbol set, or the meaning of a baked field. A mismatch
// rejects the ROM (runs empty, with a message) instead of executing garbage --
// exactly the "stale generate" trap that cost us the July-18 ROM and EEPROM v5.
//   v1: first versioned ROM (post NAMEID_BITS)
//   v2: csp_image_header_t (per-section CRCs) replaces the loose rom_* scalars
//   v3: crc_graph covers the reactive graph (rom_idg/rom_ofs/rom_edg)
//   v14: strings lost their nul terminator -- [len][chars], nothing after. Every
//        position past the first shifts, so an older table reads as garbage.
//   v15: a decl's `name` is a string HANDLE (the Nth string), not a byte
//        offset, and the table starts at byte 0 instead of 1. The 9-bit field
//        now caps the NUMBER of names at 512 rather than their bytes.
//   v16: identifier text moved into the INSTRUCTION stream as OP_SEGMENT runs
//        (the .str section is gone), and OP_NEW lost its 10-bit `ent` -- the
//        entry point comes from the module declaration, which can address the
//        whole stream.
//   v4: #buffer size is bytes -- csp_bufdecl_t.nbits became nbytes
//   v5: OP_NINSTATE + INSTATE.nxt 14->13 with implicit bit (multi-state #in)
//   v6: DECL_END_MARK / OP_END_MARK self-CRC terminators (header-corruption
//       recovery: each of rom_decl/rom_instr self-verifies without the header)
//   v7: str + state self-CRC trailers (all four sections self-verify)
//   v8: ONE contiguous image object -- magic/size/role/generation in the header,
//       sections reached by offset instead of by symbol, and a tagged prologue
//       in front of each so the whole thing can be walked with no header at all
//   v9: OBJ_BITS 5->1. An encoded index is sel:1|index:15 (global / current
//       object) and a NAMED object is reached with OP_SETO instead of a 5-bit
//       object number in every memory instruction. See the OBJ_BITS note below.
//  v10: no state section. A state is a DECL_STATES declaration (six names per
//       block, csp_states_t), so it is stored, CRC'd, baked and persisted by the
//       declaration machinery -- and the header loses n_state/crc_state/
//       ofs_states, the image loses s_states, and state_t is gone.
//  v13: OP_TMO replaces `timeout(T)` as a call, and fn_timeout is gone from the
//       builtin table -- which SHIFTS every function index after it. A baked
//       OP_CALL names its function by index, so an old image would call the one
//       next door: elapsed() where it meant timeout().
//  v12: `>` and `>=` are gone from the encoded opcodes (16, 17, 33, 34 are free)
//       and csp_instr_alu_t.swap says the operands were exchanged to get there.
//       An old image still has OP_GT at 16 and would decode it as whatever takes
//       that number next; a new image read by an old firmware would compare with
//       the operands the wrong way round, silently. Both directions have to be
//       rejected, which is what the bump does.
//  v11: csp_instr_alu_t.u -- a spare bit of the ALU word now says the operands
//       are UNSIGNED, which decides what / % >> < <= > >= compute. "The meaning
//       of a baked field" exactly: an old image reads back with u == 0 and is
//       still right (that was signed), but a NEW image in an OLD firmware would
//       compute every one of those SIGNED with no complaint. Images travel on
//       their own -- an A/B slot, a FAILSAFE flashed alone -- so that direction
//       is reachable and has to be rejected rather than run.
//  v18: interrupts -- csp_digital_t/csp_analog_t carry an `irq` trigger, and the
//       value slots carry a `fired` bit. The declaration bits were spare and
//       read back as IRQ_NONE, so an old image in a new firmware is right; a
//       NEW image in an old firmware is the direction that breaks, because
//       nothing there arms the interrupt and `? Drdy.fired` reads a bit no
//       sweep ever sets -- a rule that silently never runs.
//  v22: the header says how its VALUES read -- `role` is a byte and the byte
//       beside it is `flags` (CSP_IMG_F_*). A float constant is a Q16.16 word
//       on a fixpoint build and IEEE binary32 on a float one (ESP32), and the
//       two read each other as garbage with nothing objecting.
#define ROM_FORMAT_VERSION 23

// Format version of the SETTINGS store, which is NOT ROM_FORMAT_VERSION and not
// EEPROM_VERSION either. It needs its own because it is the one part of the
// eeprom a new firmware is REQUIRED to still understand: the other two describe
// things that are discarded on reflash, so bumping them is free. Bump this only
// when the entry encoding changes, and then either read the older one or drop it
// and SAY SO. See doc/EEPROM.md.
#define CSP_SETTINGS_VERSION 1

// RAM held for the settings store. An entry is 8 + strlen(path) bytes -- `Kp`
// costs 10, `sys.NodeID` 18 -- so 128 is around ten settings on a board and the
// host gets room to be careless. Boards override it in boards/*.h.
//
// It cannot be traded for a bitmask over the leaves, which is the obvious idea.
// csp_rt_start re-seeds every slot from its declaration, so a rebuild -- one
// more line typed at the prompt -- wipes the live value before anything could
// diff it against the source. A mask would say WHICH leaf the operator owns and
// not WHAT they set. The store is what makes a setting survive that, which is
// also why csp_settings_apply is called from csp_rt_start and not only at boot.
#ifndef CSP_SETTINGS_BYTES
#ifdef ARDUINO
#define CSP_SETTINGS_BYTES 128
#else
#define CSP_SETTINGS_BYTES 1024
#endif
#endif

// Longest path an entry may name ("obj.member"). One byte holds the length, but
// the cap is well under 255 so a corrupt length cannot walk the store off its
// end before the payload CRC is even consulted.
#define CSP_SETTINGS_MAX_PATH 63

// Longest STRING value an entry may carry -- a node name, a version tag. Same
// reason for the cap as the path above: one byte holds the length, and a short
// bound keeps a corrupt one from walking the store apart.
#define CSP_SETTINGS_MAX_STR 63

// Free as in beer.
#define CSP_IMAGE_MAGIC0 'J'
#define CSP_IMAGE_MAGIC1 'A'
#define CSP_IMAGE_MAGIC2 'M'
#define CSP_IMAGE_MAGIC3 '\n'

// What an image is FOR. A scan groups by role and picks one per role, which is
// what makes redundant copies and A/B versions fall out of the same rule
// instead of each being a special case.
// sys.Boot: no preference, take the highest generation. Not 0 -- 0 is a real
// image number, the first one /images prints.
#define CSP_BOOT_AUTO   255

#define CSP_ROLE_ROM      0   // the program
#define CSP_ROLE_FAILSAFE 1   // the one that runs when the program cannot

// How an image's values read, so a reader KNOWS instead of assuming. Since
// format 23 a float constant is IEEE binary32 in every image and a Q16.16 node
// converts it, so only the byte order is left to say; bit 0 (it said IEEE) is
// not used. The loader refuses an image whose flags are not its own
// (rom_flags_ok), and a host tool reads them to decode it.
#define CSP_IMG_F_BIG     0x02  // fields are big-endian; clear: little-endian
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#define CSP_IMG_F_ORDER   CSP_IMG_F_BIG
#else
#define CSP_IMG_F_ORDER   0
#endif
// This build's flags.
#define CSP_IMG_FLAGS     CSP_IMG_F_ORDER

// Section tags: four ASCII characters, IFF/BEAM style. Four bytes cost nothing
// here (the prologue was carrying 16 unused bits either way) and buy two things:
// a tag is findable in a hex dump or with grep over the binary, and a scan can
// match one with a single 32-bit compare instead of a table lookup.
//
// Written as four chars so they compose into an initializer: `.tag = { CSP_SECT_DECL }`.
// Not a string literal -- `char[4] = "DECL"` is legal C but not C++, and these
// headers are included from a .ino.
#define CSP_SECT_STR     'S','T','R','S'
#define CSP_SECT_DECL    'D','E','C','L'
#define CSP_SECT_INSTR   'C','O','D','E'
#define CSP_SECT_IDG     'G','I','D','G'
#define CSP_SECT_OFS     'G','O','F','S'
#define CSP_SECT_EDG     'G','E','D','G'
// ('STAT' is retired: format v10 dropped the state section. Do not reuse the
//  tag -- a v9 image walked by a v10 loader would land on it.)

// Compare a prologue tag against one of the above:  csp_tag_is(sc.tag, CSP_SECT_DECL)
// Two levels: a macro argument is split on commas BEFORE it is expanded, so the
// four-character tag has to arrive as __VA_ARGS__ and be re-expanded.
#define csp_tag_is(t, ...) csp_tag_is_(t, __VA_ARGS__)
#define csp_tag_is_(t,a,b,c,d) \
    (((t)[0]==(a)) && ((t)[1]==(b)) && ((t)[2]==(c)) && ((t)[3]==(d)))

// One header per image, at offset 0 of the image object, baked by `csp -C`.
//
// Everything the loader needs to reach a section is IN here, as a byte offset
// from the image base -- not as a pointer. Offsets survive being copied to
// another flash page or into RAM; pointers do not, and pointers cannot be
// checked against anything. `magic` lets a scan recognise an image it was never
// told about; `size` lets it step to the next one.
//
// crc_hdr is LAST and covers every byte above it -- magic, size, role,
// generation, the counts, the section CRCs AND the offsets. An offset that
// rotted would otherwise send the loader to a garbage address with nothing
// objecting, which is the wrong failure mode for the part of the system whose
// job is to notice failure. All fields are byte-stable and PACKED, so a CRC
// baked on the host matches a little-endian target (see the CSP_STATIC_ASSERT
// at csp_crc16).
typedef struct PACKED {
    uint8_t  magic[4];   // JAM\n -- start of an image
    uint32_t size;       // total bytes of the image object
    uint16_t version;    // ROM_FORMAT_VERSION at generation
    uint8_t  role;       // CSP_ROLE_*: what this image is for
    uint8_t  flags;      // CSP_IMG_F_*: how its values are to be read
    uint16_t generation; // higher is newer; orders A against B
    uint16_t n_str;      // str bytes (excl. sentinel + trailer)
    uint16_t n_decl;     // decl entries (excl. DECL_END_MARK)
    uint16_t n_instr;    // instr entries (excl. OP_END_MARK)
    uint16_t n_edg;      // edg entries (0 = no reactive graph)
    uint16_t crc_str;    // CRC-16/CCITT per section
    uint16_t crc_decl;
    uint16_t crc_instr;
    uint16_t crc_graph;  // over idg + ofs + edg (0 when n_edg == 0)
    uint32_t ofs_str;    // section DATA starts, bytes from the image base
    uint32_t ofs_decl;   // (each section's prologue sits just before its data)
    uint32_t ofs_instr;
    uint32_t ofs_idg;
    uint32_t ofs_ofs;
    uint32_t ofs_edg;
    uint16_t crc_hdr;    // over all bytes ABOVE this one -- MUST stay last
} csp_image_header_t;

// The prologue in front of each section. Two jobs the header cannot do:
//
//   - it says what the section IS, locally, so a walker that lands on an offset
//     can identify it with no header and a tool can dump an image it only half
//     understands;
//   - `len` is in BYTES, not entries, so a reader can skip a section whose tag
//     it does not know. That is what keeps a v8 image walkable by a later
//     reader; with fixed header fields alone, every added section would break
//     the walk.
//
// No CRC here: the header carries one per section and the sections carry their
// own end markers. A third copy would only give three things to disagree.
typedef struct PACKED {
    char     tag[4];     // CSP_SECT_*: four ASCII, readable in a hex dump
    uint32_t len;        // bytes of data after this prologue (trailers included)
} csp_sect_t;

// Bytes to add after a section of n bytes so the next one starts 4-aligned.
// Every element type is 8, 4 or 2 bytes, so a 4-aligned start satisfies all of
// them -- and index_t genuinely needs 2 (an unaligned 16-bit load faults on
// Cortex-M0). The packed decl/instr types claim alignment 1 and would otherwise
// be placed at any odd offset, costing byte-wise access for nothing.
#define CSP_PAD4(n)  ((4 - ((n) & 3)) & 3)

// Bytes after a section whose data ends at image offset `o', so the NEXT
// section's data -- after its 8-byte prologue -- starts on a multiple of 16
// (ROM format 23): every section at a natural offset, a record at the start of
// a hex dump's line, and two images compared or converted word for word. The
// padding is part of the section's `len', so a walk by len steps over it.
#define CSP_PAD16(o) ((16 - (((o) + 8) & 15)) & 15)
#define CSP_MASK(n, bn) ((n) & ((1 << (bn))-1))

typedef const char rochar;                // PROGMEM string character type
typedef const struct rostr* rostring_t;  // PROGMEM string object type

// strlen for a string that may live in flash. Walking one with s[n] reads the
// wrong address space on AVR, and the plain `const char*` a helper takes hides
// that from the compiler -- so anything holding a rochar* uses this.
extern int ro_strlen(rostring_t s);


// strncmp against a flash string. NOT ro_memcmp: memcmp compares all n bytes
// even when the flash entry is shorter, reading past its end -- comparing
// "listing" (7) against "list" (4) walks 3 bytes off the array.
extern int ro_strncmp(const char* a, rostring_t b, int n);

extern int ro_strcmp(const char* a, rostring_t b);

// Copy a flash string into RAM, at most max-1 chars plus a terminator; returns
// the copied length. For the few places that need a RODATA string as a plain
// char* -- see RO_TSTR below.
extern int ro_strcpy(char* dst, rostring_t src, int max);

// A tstr_t naming a RODATA string, materialized on the stack. The string table
// and the name comparators take RAM pointers (new_string memcpy's the text in),
// so an internal name kept in flash has to be pulled into RAM to be used as a
// declaration name. Buffer is sized for those internal names; anything longer
// truncates, which is why this is not a general-purpose conversion.
#define RO_TSTR(var, ros)					\
    char var##_b[12];						\
    tstr_t var = { var##_b, ro_strcpy(var##_b, (ros), sizeof(var##_b)) }

// A .ino compiles this header as C++, where _Static_assert is only an extension
// (the SAMD toolchain accepts it, the older AVR one rejects it outright).
#if defined(__cplusplus)
#define CSP_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define CSP_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define INDEX_BITS   (OBJ_BITS+DECL_BITS)
// A relative body length / entry-point index that shares the 32-bit instruction
// word with a full index_t member (enter/leave/new): 32 - INSTR_COMMON(6) -
// index_t(16) = 10 bits. This caps a module body / entry offset at 1024, which is
// independent of (and smaller than) the INSTR_BITS instruction-count ceiling.
#define BODY_BITS    10
#define REG_BITS     4   // r0..r15
#define FUNC_BITS    5   // 0..31 (need more!)
#define PART_BITS    4
// The two values the 1-bit selector of an encoded index can take. Not object
// numbers: GLOBAL means "base 0" and CURRENT means "base st->cbase". A NAMED
// object is reached by pointing cbase at it with OP_SETO first.
#define GLOBAL       0                       // global level
#define CURRENT      ((1 << OBJ_BITS)-1)     // current obj
#define MAX_INDICES  (1UL << INDEX_BITS)   // 1<<16: needs the long on a 16-bit int
#define MAX_REGS     (1 << REG_BITS)
// 1L, for the same reason MAX_INDICES needs the UL, and it is the same trap one
// bit lower down: INSTR_BITS and DECL_BITS are 15, and on AVR an `int` is
// SIXTEEN bits, so `1 << 15` is INT_MIN -- minus 32768, not plus.
//
// What that did, measured on a mega (2026-09-09): every guard that reads
//
//     if ((st->ps.nd - st->rom_nd) >= MAX_DECLS || !mem_fits(...))
//
// compares an int against a NEGATIVE ceiling and is therefore always true. The
// first declaration setup tried to add was refused, and the board said
// `setup failed: out of memory` with an empty program and 4184 bytes of free
// pool. rom_scan_instr's `for (p = 0; p <= MAX_INSTRS; p++)` ran zero times for
// the same reason, and /memory printed the ceiling as `-` because mem_row takes
// an int32_t and saw a negative number -- which is what made it visible.
//
// A long is right on both: the comparisons promote to it and the value is the
// 32768 the encoding actually allows.
// MINUS ONE, and that is not an off-by-one -- it is what makes the value fit an
// `int` on a target where an int is sixteen bits.
//
// An instruction index is INSTR_BITS wide, so the largest one is 32767, and
// that fits an int16 exactly. The COUNT 32768 does not. alloc_instr_ptr uses
// the ceiling as a scratch sentinel:
//
//     if (st->cs->ap == NULL) {
//         i = MAX_INSTRS;        // int i -- 32768 truncates to -32768 on AVR
//
// and hands it back through `int* pos`, where a caller may use it as an index:
// ram_instr_at(st, -32768) is a wild pointer, and on AVR a silent one.
//
// So the cap is the largest INDEX rather than the count. It costs one slot out
// of 32768 and removes a value that cannot be represented where it is stored.
#define MAX_INSTRS   ((1L << INSTR_BITS) - 1)
#define MAX_DECLS    ((1L << DECL_BITS) - 1)
// The input/output/timer lists and the buffer heap are sized to what the program
// actually declares (csp_estimate -> csp_rt_start), so they have no MAX_* here.
// What remains are limits the ENCODING imposes, not reservations: an index must
// fit its bit field.
// Concurrent variable refs on the RHS of one <- binding: parse-time scratch
// (var_buf), bounded by expression size, not by memory.
#if defined(__AVR__)
#define MAX_VARREFS  4    // tiny RAM: keep <- expressions short
#else
#define MAX_VARREFS  16
#endif
// The highest object number the ENCODING can carry: csp_object_t.m and
// csp_instr_seto_t.obj are both 16 bits, and 0 is reserved for the global base.
// This is not a reservation -- offs[]/object[]/module[] are sized to what a
// program actually declares (csp_estimate) and laid out with the other derived
// tables. What binds in practice is the arena, and that fails at rebuild with
// ERR_TOO_MANY_DECLARATIONS. This only refuses a number that cannot be stored.
#define MAX_OBJECT_NUM 0xffffu
// (buffers need no MAX_*: csp_view_t.buf is as wide as the nbuf counter feeding it)
// Highest rule number #disable can address. A fixed bitset on csp_rt_t (it has
// to outlive every rebuild), so this is RAM spent whether or not it is used --
// 128 bits = 16 bytes. Programs with more rules than this still RUN fine; only
// #disable refuses past the cap.
#define MAX_DIS_RULES 128
#define DIR_BITS 2
#define TYPE_BITS 4  // supports up to 15 types & objects
// The same mask as a NAME, so a word can say it: CSP_MASK is a macro over an
// expression and utils/words.terms can only name a constant.
#define TYPE_MASK ((1 << TYPE_BITS) - 1)
#define ENDIAN_BITS 2

// Queue entry: pack obj and ip together
// A pending-work key packs (rule ORDINAL, object) -- ORDINAL IN THE HIGH BITS.
// That order is the whole point: ordinals are handed out in instruction order
// (number_rules), so walking keys upwards evaluates rules in the order they are
// written, and a rule added later overrides an earlier one -- which is how a
// running program gets patched. Keying obj-major instead would run a late global
// patch before the object rules it is meant to override.
//
// The object field is st->es.obj_shift wide -- sized to the objects that EXIST, not
// to OBJ_BITS. A program with no objects gets a 0-bit field (one slot per rule);
// one with 10 objects gets 4 bits, not 5. A shift, not a multiply by nq+1, so the
// decode stays a mask and the set can still be walked a word at a time.
#define MAKE_QENTRY(st, obj, ord) (((ord) << (st)->es.obj_shift) | (obj))
#define QENTRY_OBJ(st, e)         ((e) & ((1u << (st)->es.obj_shift) - 1))
#define QENTRY_ORD(st, e)         ((e) >> (st)->es.obj_shift)
#define MAX_STACK_DEPTH 4
#define NAME_BITS    5
#define MAX_STR_BUF  CSP_STR_BYTES   // total bytes of identifier text in RAM

// --- string segments -------------------------------------------------------
//
// RAM string bytes live in the DECLARATION pool, in runs of DECL_SEGMENT: a
// header slot with the payload count, then the slots holding characters. The
// decl pool is the only allocator here that hands out permanent memory LAZILY
// (the middle is reset by every rebuild; the two growing ends are anchored once
// in csp_mem_init), so a segment inherits exactly the growth the table needs and
// mem_fits() already counts it.
//
// ONE SIZE FOR EVERY PLATFORM. Not because an image forces it -- a segment
// never reaches one, since csp -C writes a flat string section and a board's own
// names live in flash -- but because two sizes would be two layouts to reason
// about for no gain. 128 is what an AVR can spare: 17 slots is 136 bytes of a
// 512-byte arena, about what its old fixed ram_str took, while a host arena
// does not notice either way.
//
// The cost is 6% metadata (a whole 8-byte slot to carry 4 bytes of header) plus
// ~2% lost to strings that do not fit at the end of a segment. A record may not
// straddle a boundary: csp_str_at hands out a raw char* into one.
#define CSP_STR_SEG_BITS  7
#define CSP_STR_SEG_BYTES (1u << CSP_STR_SEG_BITS)          // 128
#define CSP_STR_SEG_MASK  (CSP_STR_SEG_BYTES - 1u)
#define CSP_STR_SEG_SLOTS (CSP_STR_SEG_BYTES / sizeof(csp_instr_t))

// How many segments the map can hold. A table, not a format -- it may differ per
// target. 512 names of the longest kind would want ~132; a host can afford that,
// a small part cannot and will run out of arena long before.
#ifndef CSP_STR_MAX_SEGS
#if defined(__AVR__)
#define CSP_STR_MAX_SEGS 4
#elif defined(ARDUINO) || defined(CSP_SMALL_TARGET)
#define CSP_STR_MAX_SEGS 16
#else
#define CSP_STR_MAX_SEGS 136
#endif
#endif


// Scratch for the up-to-three %s arguments an error message carries. Its own
// buffer, not the top of the name table: an error argument is a COPY of a name
// (a ROM one lives in flash, and neither fprintf nor csp_print_error can tell
// the segments apart from a pointer), it lives for one message, and sharing
// space with the table meant a long program could not report what was wrong
// with it. Same reasoning as CSP_DEFINE_BYTES.
//
// LOAD-TIME DIAGNOSTICS: the texts a node prints when it REFUSES an image -- a
// bad CRC, a settings section in a format it does not know, a patch built for
// another ROM version. Fifteen of them, and on uno_bare they were 718 bytes of
// an image with 32256 to spend.
//
// 0 does NOT make the node silent. It keeps every line, in the same place and
// with the same numbers after it, and replaces the TEXT with the message's
// number -- "L7 3" where a full build says "eeprom rejected: patch is ROM
// format 3". A node that refuses its EEPROM still says so and still says which
// check failed; what it stops carrying is the sentence. doc/LOAD_CODES.md is
// the table. This is what an exec-only node can afford, for the same reason
// CSP_ERR_STR_BYTES 0 is: there is no one at the other end reading prose.
#ifndef CSP_LOAD_DIAG
#define CSP_LOAD_DIAG 1
#endif

#if CSP_LOAD_DIAG
#define LOADTXT(n, s)  s
#else
#define LOADTXT(n, s)  "L" #n " "
#endif

// Three arguments of a name each, and a name is bounded by the line length.
//
// 0 is a real setting, and the one an EXEC-ONLY node wants: it has no
// csp_print_error (nothing calls it, so err_tab and its 1294 bytes of text are
// garbage-collected out of the image already), so a copied name has nowhere to
// go. Boards say so with {err_str_bytes, 0}; the buffer then leaves the struct
// and csp_set_err_arg_* record the error and clear the argument.
#ifndef CSP_ERR_STR_BYTES
#define CSP_ERR_STR_BYTES 128
#endif

// The disassembler's scratch, where ONE rendered rule is built. It was sized to
// MAX_STR_BUF, which is a different quantity entirely -- the whole name table --
// and the cursor into it is a uint8_t, so on the host 3841 of those 4096 bytes
// could never be reached. A rendered line is what it has to hold.
#define MAX_EXPRBUF  ((MAX_STR_BUF < 255) ? MAX_STR_BUF : 255)

// --- #define: compile-time names, and NOT in the string table ---------------
//
// `#define NAME VALUE` binds a name to a constant for the COMPILER only. The
// value is folded into the code exactly as a #constant's is; the difference is
// that the NAME is forgotten as soon as the program is built. It never becomes
// a declaration, never reaches ram_str, and never appears in a ROM image.
//
// WHY IT NEEDS ITS OWN BUFFER. The obvious place -- ram_str -- would buy
// nothing: that array is already double-ended (names grow up from 0, error
// strings down from MAX_STR_BUF), so a define stored there competes for the
// very 512 bytes it is meant to relieve. And the ceiling is not the buffer but
// NAMEID_BITS: a declaration's name field is 9 bits, so ROM and RAM names
// together cannot pass 512 whatever the buffer's size. A define has no
// declaration and therefore no name field, which is exactly what puts it
// outside that limit.
//
// Entries are LENGTH-NAME-TYPE-VALUE, bump-allocated and searched linearly.
// Programs have a handful of defines, not hundreds, and a linear walk over a
// few hundred bytes at parse time costs nothing worth a table.
//
// Sized by what the build can DO, not by which chip it is for:
//
//   CSP_EXEC_ONLY   0. There is no parser, so a #define cannot be created --
//                   the buffer would be RAM spent on a feature the build does
//                   not have. This is the tier CoCo (ATmega328p) runs: it
//                   executes a ROM image compiled on the host, where the names
//                   were already folded away and forgotten.
//   ARDUINO         128. The REPL can still take a #define at the prompt, but
//                   a 2K part should not spend more than that on names it is
//                   going to throw away.
//   host            512.
//
// Set to 0 explicitly to refuse them entirely.
#ifndef CSP_DEFINE_BYTES
#if defined(CSP_EXEC_ONLY)
#define CSP_DEFINE_BYTES 0
#elif defined(ARDUINO) || defined(CSP_SMALL_TARGET)
#define CSP_DEFINE_BYTES 128
#else
// Large on a HOST, where this is a few hundred bytes of a megabyte-scale arena.
// 512 was not enough for private/pilot: twenty-one #defines, and adding two
// command codes tipped it over. The failure is honest ("too many #define names
// -- max 512 bytes") but it is a limit about the BUILD, not about the program,
// and a host has no reason to impose a board's.
//
// 2048 since boards/bridgezone: a module's #local names ride in the same
// buffer while the module is parsed, and its Output state machine has sixty of
// them on top of the program's defines.
//
// A board still gets 128, or 0 when it has no parser at all -- a #define is a
// compile-time name and an exec-only node cannot make one.
#define CSP_DEFINE_BYTES 2048
#endif
#endif

#define MAX_NAME_LEN 31    // max var name len
#define MAX_ARGS     4     // max number of arguments to function

// Reserved state numbers, installed by csp_rt_init in this order. INIT is the
// boot state (cycle()==0), NORMAL the running state. FAILSAFE is the designated
// safe state: once the State variable holds it, it is STICKY -- no rule may
// leave it, only a reset -- so a safe configuration cannot be bounced out of by
// a flaky guard. Its `#in FAILSAFE` block (at most one) drives outputs to a
// known-safe setting. User states are numbered from FAILSAFE+1 up.
#define STATE_INIT     0
#define STATE_NORMAL   1
#define STATE_FAILSAFE 2

// Also the sentinel for an xindex_t: it is XOBJ_GLOBAL with an impossible decl
// index, so `x == BAD_INDEX` reads the same on both types.
#define BAD_INDEX   ((index_t)(MAX_INDICES-1))

// Slots in the unpacked-decl cache (csp_rt_t.dcache). ONE is enough because
// decl() below is a statement expression: the pointer is consumed by the load
// on the next line, so two decl() reads in one expression can interleave as
// whole units but never inside one. Raising it only buys room for code that
// holds a csp_decl_ref pointer itself -- don't.
#ifndef CSP_DCACHE_N
#define CSP_DCACHE_N 1
#endif
#define PARSE_ERROR -1

// Decode/encode an index_t. `u` suffixes throughout: DECL_BITS is 15, and on a
// 16-bit int (AVR) a plain `1 << 15` is undefined.
#define INDEX(n)  ((index_t)((n) & ((1u << DECL_BITS)-1u)))
// The same mask as two bytes, for a generated micro-csp LIT16 operand. Derived
// from DECL_BITS like INDEX itself, so the two cannot drift.
#define INDEX_MASK_LO  ((uint8_t)(((1u << DECL_BITS)-1u) & 0xFFu))
#define INDEX_MASK_HI  ((uint8_t)((((1u << DECL_BITS)-1u) >> 8) & 0xFFu))
#define OBJ(n)    ((unsigned)((n) >> DECL_BITS))
#define MAKE_INDEX(obj,x) ((index_t)(((unsigned)(obj) << DECL_BITS) | \
				     ((unsigned)(x) & ((1u << DECL_BITS)-1u))))

// --- xindex_t: what the COMPILER carries -------------------------------------
// An index_t has ONE selector bit, so it can say "global" or "this object" and
// nothing else. The compiler needs a third thing -- "object 7", from `safe.State`
// -- for as long as the reference is travelling from the parser to the emitter.
// xindex_t is that: obj:16 | index:16, narrowed to an index_t by asm_mem_part /
// asm_memi, which emit OP_SETO when the object turns out to be a named one.
//
// Object in the HIGH half on purpose. A xindex_t accidentally assigned to an
// index_t loses the object and reads back as GLOBAL -- wrong object, visibly, in
// a test -- rather than landing on some other object's storage.
typedef uint32_t xindex_t;
#define XOBJ_GLOBAL   0u
#define XOBJ_CURRENT  0xffffu             // "the object being executed"
#define XIDX(n)       ((index_t)((n) & 0xffffu))
#define XOBJ(n)       ((unsigned)(((n) >> 16) & 0xffffu))
#define MAKE_XINDEX(obj,x) (((xindex_t)(unsigned)(obj) << 16) | (index_t)(x))
// A global xindex is its bare decl index (XOBJ_GLOBAL == 0), so a plain index
// widens for free -- but say so where it happens.
#define XGLOBAL(x)    ((xindex_t)(index_t)(x))

#define MAX_PARSE_STACK_DEPTH 10
// A line's tokens. On a host the line may be an expansion (CSP_EXPAND): one
// `[| i=0..5 : B[i] << i]' is six terms of eight tokens. A token's position
// is a byte in the grammar's values (LR_IV), so 255 is the ceiling.
#ifdef CSP_EMBEDDED
#define MAX_LINE_TOKENS 24
#else
#define MAX_LINE_TOKENS 240
#define CSP_EXPAND          // `[i=a..b] <line>' and `[op i=a..b : <expr>]'
#define CSP_FAULTS          // set_fault/clear_fault in a --sim, /fault
#endif

#define CSP_TRUE  1   // a comparison is 1 or 0, as in C
#define CSP_FALSE 0

typedef enum {
    V_VOID     = 0,  // value / don't care
    V_INTEGER  = 1,  // signed integer
    V_UNSIGNED = 2,  // unsigned integer
    V_FLOAT    = 3,  // floating point
    V_STRING   = 4,  // string index
    V_INDEX    = 5,  // declaration index (pass index, not value)
    // match types (not passed in type code)
    V_NUMBER   = 6,  // V_INTEGER | V_FLOAT
    V_ANY      = 7,  // 7 - V_INTEGER | V_FLOAT | V_STRING | V_INDEX
    // object types type that can be use for builtin functions
    V_TIMER    = 8,
    V_DIGITAL  = 9,
    V_ANALOG   = 10,
    V_FIELD    = 11,
    V_EDGE     = 12,    // match type: a #digital, or a #variable that is not a
                        // #local -- what rising() and falling() take
} vtype_t;

// A flag on a CONFIG vtype (what decl_cfg_vt returns), above TYPE_BITS so the
// switches that mask still see the plain type. Everything that indexes a table
// by a cfg vtype must mask -- see CSP_PART_LAY.
//
// V_ANALOG says "this slot is laid out as an analog leaf"; it says nothing about
// how to READ the 16-bit value in it. The declaration's own vt does, and it used
// to be discarded here: `#analog X signed` parsed and meant nothing.
#define CFG_SIGNED 0x10

// create argument type bitmask
#define MAKE_TYPE0()            0
#define MAKE_TYPE1(t0)          (t0)
#define MAKE_TYPE2(t0,t1)       ((t0)|((t1)<<4))
#define MAKE_TYPE3(t0,t1,t2)    ((t0)|((t1)<<4)|((t2)<<8))
#define MAKE_TYPE4(t0,t1,t2,t3) ((t0)|((t1)<<4)|((t2)<<8)|((t3)<<12))

typedef enum {
    E_NATIVE    = 0x00,    
    E_LITTLE    = 0x01,
    E_BIG       = 0x02,
    E_UNDEFINED = 0x03,
} vendian_t;

typedef int32_t  ivalue_t;
typedef uint32_t uvalue_t;
typedef int32_t  sindex_t;

typedef struct PACKED {
    unsigned long period:28; // timeout value ms (74h max)
    unsigned req:1;          // written this cycle: csp_output_timer acts on val
    unsigned fired:1;        // timeout occurred this cycle (edge-triggered)
    unsigned running:1;      // timer is runnig (tx is valid time)
    unsigned val:1;          // one bit value 1 = (re)start, 0 = stop
} tvalue_t;

// cfg is the request "this pin's configuration changed, apply it to the
// hardware". A rule writing .pin/.port/.dir/.pullup/.pulldown only moves bits in
// the value slot; pinMode is called from the board layer, which needs to be
// told. Both slots below are exactly the 32 bits of a value_t with it.
typedef struct PACKED {
    uint8_t cfg:1;     // configuration changed, board must re-apply it    
    uint8_t pin:PIN_BITS;
    uint8_t port:PORT_BITS;
    uint8_t dir:DIR_BITS;
    uint8_t pullup:1;
    uint8_t pulldown:1;
    uint8_t val:1;    // we may shift in bits...?
    // An interrupt. Set by csp_input_event for ONE cycle, read as `Drdy.fired`,
    // and
    // taken from the TOP of val rather than from a new word: only bit 0 of val
    // is ever read (csp_part.h gives PART_VAL the PLC_1 row), so the fifteen
    // above it were free and shift-in still has fourteen left.
    uint8_t fired:1;
    // `invert`: the pin is driven and read as val ^ invert. The program sees
    // the value; only the board layer sees the level.
    uint8_t invert:1;
} dvalue_t;

// A digital slot's value as the PIN has it, and a pin's level as the value:
// the same xor both ways. The board layer uses these and nothing else.
#define CSP_D_LEVEL(vptr)      (value_get_d_val(vptr) ^ value_get_d_invert(vptr))
#define CSP_D_VALUE(vptr, lvl) ((lvl) ^ value_get_d_invert(vptr))

// No endian here, unlike csp_analog_t further down. The declaration keeps it and
// .endian answers from there; the copy that used to sit in this slot was written
// by setup, echoed back by .endian and read by nothing else -- byte order that
// MEANS something lives in csp_view_t.endian, which is what a bound field lays
// itself out with. Those two bits pay for cfg and leave one spare.
typedef struct PACKED {
    uint8_t cfg:1;    // configuration changed, board must re-apply it
    uint8_t pin:PIN_BITS;
    uint8_t port:PORT_BITS;
    uint8_t dir:DIR_BITS;
    uint8_t pwm:1;
    uint8_t fired:1;  // interrupt: set for ONE cycle, read as `Drdy.fired`
    uint16_t val:16;
} avalue_t;

typedef enum  {
    PART_VAL = 0,
    PART_PIN = 1,
    PART_PORT = 2,
    PART_DIR  = 3,
    PART_PWM  = 4,
    PART_ENDIAN = 5,
    PART_PULLUP = 6,
    PART_PULLDOWN = 7,
    PART_PERIOD = 8,
    PART_FIRED = 9,
    PART_ID = 10,
    PART_RX = 11,  // TR_CAN buffer: a frame arrived and is now readable
    PART_TX = 12,  // TR_CAN buffer: write 1 to force a send this cycle
    PART_DLC = 13, // TR_CAN buffer: bytes to send / bytes last received
    PART_LEN = 14, // V_STRING: characters in the string. Read-only -- a string
		 // variable holds a POSITION, and lengths are a property of
		 // what it points at, not of the variable.
    PART_LAST,
} csp_part_t;

CSP_STATIC_ASSERT(PART_LAST <= (1 << PART_BITS), "too many parts");

// Which parts describe CONFIGURATION rather than state -- the ones a settings
// entry may carry across a reboot and a reflash (see doc/EEPROM.md). `Led.pin`
// says how this board is wired; `Led` (PART_VAL) turns the LED on to see which
// one it is, and only the first is worth keeping.
//
// A RANGE, and the assert below is what keeps it one: PIN..PERIOD are contiguous
// above, so reordering the enum without moving this line would silently start
// persisting `fired` or a CAN transmit flag.
#define CSP_PART_IS_CFG(p) (((p) >= PART_PIN) && ((p) <= PART_PERIOD))
CSP_STATIC_ASSERT(PART_PERIOD - PART_PIN == 7, "config parts no longer contiguous");

// How to reach a leaf's value. Everything lives in the buffer heap.
// See doc/DESCRIPTORS.md.
// A leaf either OWNS its storage or is a view INTO someone else's. That is the
// distinction that decides whether it needs a csp_buf_t at all.
//
// A csp_buf_t is 16 bytes -- hp, nbytes, transport, dir, flags, dlc, a 32-bit
// xref and an owner index. A leaf that owns four bytes nobody looks into needs
// exactly one of those fields, `hp`, and used to be given all sixteen: measured
// at 38 bytes of RAM per `#variable` on a mega, of which 16 were this. An owner
// carries its heap offset in `pos` instead and allocates no buffer.
//
// Only a #buffer is ever a view PARENT -- `bind` refuses anything else
// (csp_parse_variable checks DECL_BUFFER), and a #field lives inside one by
// construction -- so nothing can be left pointing at a buffer that no longer
// exists.
typedef enum {
    VIEW_SLOT = 0,   // OWNS: a value_t struct at heap offset `pos`
    VIEW_HEAP = 1,   // VIEW: bit-field at bit `pos` of buffer `buf`
    VIEW_OWN  = 2,   // OWNS: bit-field of `len`+1 bits at heap offset `pos`
} view_kind_t;

// SLOT is 0 so "does this leaf own a plain value_t struct" is a test against
// zero. The two owning kinds differ only in how the bytes are read: SLOT is a
// whole value_t (config parts packed into it), OWN is a width the declaration
// gave, which may be narrower than a byte.
#define VIEW_OWNS(v)  ((v)->kind != VIEW_HEAP)

#define VIEW_F_SIMPLE 0x01   // covers the whole storage, byte aligned, native
#define VIEW_F_GLOBAL 0x02   // VIEW_HEAP: buf id is global (not object-offset)
#define VIEW_F_LOCAL  0x02   // VIEW_OWN: a #local -- SINGLE-BUFFERED, its
			     // pos is in the DLOCAL region (st->lheap) and both
			     // directions resolve there, so a rule reads back
			     // what an earlier rule in the SAME cycle wrote.
			     // VIEW_SLOT: a #constant/#param, likewise one
			     // copy in DLOCAL -- nothing but setup and `>`
			     // writes it, and those wrote both slots alike.
			     // Shares bit 1 with VIEW_F_GLOBAL because
			     // `kind` already tells the two apart, and the flags
			     // field has no third bit to spend. It used to be
			     // BUF_F_LOCAL on the buffer -- which is gone.

#define VIEW_F_BITS 2
#define VIEW_LEN_BITS 6      // max length is 64 bits
#define VIEW_MAX_LEN  (1 << VIEW_LEN_BITS)
#define VIEW_MAX      (VIEW_MAX_LEN-1)

typedef uint8_t csp_view_t[6];

// csp_buf_t.transport -- what the buffer is bound to on the outside.
//
// TWO SHAPES, and the difference decides where the work happens:
//
//   ASYNCHRONOUS (CAN, UDP) -- packets arrive on their own. csp_buf_input
//   collects whatever showed up; csp_buf_output sends what changed. Nothing
//   here initiates a read.
//
//   SYNCHRONOUS (I2C, SPI) -- a master transaction, and WE are the master.
//   csp_buf_output starts the transfer and csp_buf_input collects it on the
//   NEXT cycle, so a 14-byte read at 100 kHz (1.4 ms, against a 2 ms sample
//   period) costs no loop time at all. The data is one cycle old, which is the
//   trade: overlapped, not blocking.
//
// The numbers are ABI -- a ROM image carries them -- so they are never
// reordered and a retired one is never reused.
typedef enum {
    TR_NONE = 0,        // plain RAM buffer
    TR_PIN  = 1,        // reserved: pin-mapped
    TR_CAN  = 2,        // a CAN frame; xref is the frame id
    TR_I2C  = 3,        // a register read/write; xref is bus/addr/reg
    TR_SPI  = 4,        // a transfer; xref is bus/cs-pin/command
    TR_UDP  = 5,        // a datagram; xref is the IPv4 address, port is separate
    // The node's OWN console wire, tapped at one of its two ends. Neither has
    // an endpoint to name, so xref and port are 0 for both.
    //
    //   TR_CONSOLE  the serial port.  in = TYPED,   out = SHOWN
    //   TR_REPL     the interpreter.  in = PRINTED, out = fed in as typed
    //
    // A STREAM, not a frame -- which is why both are drained a whole buffer at
    // a time rather than one datagram at a time, and why nothing here is ever
    // dropped for being overtaken the way a datagram is. Bytes have no newer
    // version of themselves.
    TR_CONSOLE = 6,
    TR_REPL    = 7,
    // streams
    TR_TCP     = 8,
    TR_UART    = 9,
    // A cellular modem's text messages. A stream like UART -- a message in is
    // its text and a newline, bytes out are gathered into messages -- and
    // xref is the string #param listing the numbers allowed to use it. See
    // csp_sms_* in csp_transport.c.
    TR_SMS     = 10,
    // A 1-Wire device on a pin. Synchronous like I2C: start converts, done
    // reads. xref is the pin (TR_OW_XREF); the buffer's port is the string
    // #param holding the device's ROM id. See csp_onewire_*.
    TR_ONEWIRE = 11,
} transport_t;

// Is this transport an end of the node's own console wire? Both ends share
// their storage (one ring each) and neither has an endpoint, so the places that
// care ask this rather than naming the two.
#define TR_IS_CON(t)  (((t) == TR_CONSOLE) || ((t) == TR_REPL))

// Is this transport one WE start? The two synchronous buses are, and that is
// the only place the distinction is needed.
#define TR_IS_SYNC(t)  (((t) == TR_I2C) || ((t) == TR_SPI) || \
			((t) == TR_ONEWIRE))

// What makes an interrupt fire. Three bits in csp_digital_t/csp_analog_t; IRQ_NONE
// is 0 so a declaration that never mentions one is not an interrupt source, and
// an image from before v18 reads back correctly.
//
// NOT every part has all of these -- STM32's EXTI has no level trigger at all --
// so csp_board_irq_attach REFUSES what the silicon cannot do rather than arming
// something else. chips/*/*.terms carry which, and `gen_chips.erl --irq-of`
// prints them.
//
// IRQ_READY is not an edge: it is the device's own event, for a part that has
// one -- a conversion that finished, a frame that arrived.
typedef enum {
    IRQ_NONE    = 0,
    IRQ_RISING  = 1,
    IRQ_FALLING = 2,
    IRQ_BOTH    = 3,
    IRQ_HIGH    = 4,
    IRQ_LOW     = 5,
    IRQ_READY   = 6,
    // NOT a trigger and never stored in a declaration: the spelling `soft`
    // reaches parse_opts through the same lookup and sets a flag instead. It
    // sits here so trig_from_tstr has one return type.
    IRQ_SOFT    = 7,
} trigger_t;

// How deep blocks may nest. ONE limit for `#in` and `#when` together, because
// they share one stack -- `#end` closes whichever opened last, and it cannot do
// that from two separate counters.
#define CSP_MAX_BLOCK 8

// How many interrupt sources one program may have. The pending set is a
// uint32_t an ISR ORs into, which is what fixes the number: a wider set is not
// a bigger array but a read-and-clear that is no longer one instruction on a
// 32-bit part, and no board here comes close (STM32 has 16 EXTI lines, an LPC
// has four EINTs).
#define CSP_MAX_EVENTS 32

// How xref is packed, per transport. One 32-bit constant carries the whole
// endpoint for every transport but UDP, whose address and port do not fit in
// one -- see csp_buf_t.port.
//
//   TR_CAN   the frame id:32
//   TR_I2C   bus:8,addr:8,reg:8  (24 bit)
//   TR_SPI   bus:4,port:4,pin:5,cmd:16 (29 bit)
//   TR_UDP   the IPv4 address in host order; 0 means "listen on any"
//   TR_TCP   the IPv4 address in host order; 0 means "accept from any"
//   TR_UART  unit << 28 | baud. The board has already muxed the pins -- a
//            program names a UNIT, the way `i2c 3` and `spi 1` do -- so one
//            constant carries the whole endpoint and there is no pair to keep
//            adjacent. Baud 0 means "leave the board's own setting alone".
// A #param in place of the number -- `can Id`, `tcp Port` -- and the endpoint
// constant holds CSP_EP_PARAM | the #param's declaration instead. Its VALUE is
// read when the node starts, after the settings (csp_rt_start), so one image
// serves many ids and ports and `cs node set Port` + save moves a node. Bit 30:
// no frame id (29 bits) and no port (16) reaches it.
#define CSP_EP_PARAM        0x40000000UL
#define CSP_EP_IS_PARAM(v)  (((uint32_t)(v) & 0xC0000000UL) == CSP_EP_PARAM)
#define CSP_EP_DECL(v)      ((index_t)((uint32_t)(v) & 0xFFFF))

#define TR_I2C_XREF(bus,addr,reg)  (((uint32_t)(bus) << 16) | \
				    ((uint32_t)(addr) << 8) | (uint32_t)(reg))
#define TR_I2C_BUS(x)   (((x) >> 16) & 0xff)
#define TR_I2C_ADDR(x)  (((x) >> 8) & 0xff)
#define TR_I2C_REG(x)   ((x) & 0xff)

#define TR_OW_XREF(port,pin)  (((uint32_t)(port) << 8) | (uint32_t)(pin))
// TR_SMS: the string #param listing the numbers, and the one holding the SIM
// PIN -- stored plus one, so 0 is "the card has none".
#define TR_SMS_XREF(owners,pin) ((uint32_t)(owners) | \
				  ((uint32_t)((pin) + 1) << 16))
#define TR_SMS_OWNERS(x)      ((index_t)((x) & 0xffff))
#define TR_SMS_HAS_PIN(x)     (((x) >> 16) != 0)
#define TR_SMS_PIN(x)         ((index_t)(((x) >> 16) - 1))
#define TR_OW_PORT(x)  (((x) >> 8) & 0x0f)
#define TR_OW_PIN(x)   ((x) & 0xff)
#define TR_UART_XREF(unit,baud) (((uint32_t)(unit) << 28) | (uint32_t)(baud))
#define TR_UART_UNIT(x)  (((x) >> 28) & 0x0f)
#define TR_UART_BAUD(x)  ((x) & 0x0fffffffu)

#define TR_SPI_XREF(bus,po,pi,cmd) (((uint32_t)(bus) << 24) | \
				    ((uint32_t)(po) << 20) | \
				    ((uint32_t)(pi) << 16) | (uint32_t)(cmd))
#define TR_SPI_BUS(x)   (((x) >> 24) & 0x0f)
#define TR_SPI_PORT(x)  (((x) >> 20) & 0x0f)
#define TR_SPI_PIN(x)   (((x) >> 16) & 0x1f)
#define TR_SPI_CMD(x)   ((x) & 0xffff)

// One #route, resolved from declaration indices to buffer ids at rt_start.
typedef struct {
    index_t src;
    index_t dst;
} csp_rpair_t;

typedef uint8_t csp_buf_t[16];

// csp_buf_t.flags
#define BUF_F_DIRTY  0x01  // a field changed: an out frame needs sending.
			   // Set at commit (the dset walk already resolves the
			   // owning buffer), cleared by csp_can_output.
#define BUF_F_RXPEND 0x02  // a frame arrived this cycle, not committed yet
#define BUF_F_RX     0x04  // ...and now it is. Set at commit so it is visible
			   // in the SAME cycle as the data it describes, which
			   // is what makes `? F.rx` line up. Lives one cycle.
#define BUF_F_TX     0x08  // a rule asked for a send (F.tx = 1), regardless of
			   // whether any field changed -- cyclic PDO
// THE ENDPOINT REFUSED IT, and it will not be asked again. Today: a UDP port
// another process already holds. The port says so once on stderr and then goes
// quiet, which is a line you scroll past in a banner -- and afterwards there is
// NOTHING to distinguish "nobody is sending" from "this program was never
// listening". /state marks it, which is the whole reason the flag exists.
// This buffer is a ROUTE SOURCE: the route drains it, not the ordinary input
// pass. One owner per buffer -- with both pulling, the chunk the input pass
// took would land in the buffer and never be sent.
#define BUF_F_ROUTED 0x40
#define BUF_F_DEAD   0x20
#define BUF_F_BUSY   0x10  // TR_IS_SYNC: a transaction is in flight. Set when
			   // csp_buf_output starts one, cleared when
			   // csp_buf_input collects it. Without it a slow bus
			   // gets a second transfer queued on top of the first
			   // every cycle, and the bus never drains.
// (BUF_F_LOCAL is gone: a #local owns its storage and has no buffer to carry a
// flag. It is VIEW_F_LOCAL on the view now -- no extra bit, since VIEW_F_GLOBAL
// is a VIEW_HEAP meaning and `kind` separates the two.)

#if defined(USE_FIXPOINT) && (USE_FIXPOINT == 1)
#include "csp_fixpoint.h"
typedef fixpoint_t fvalue_t;
#define FVALUE_IS_FIXPOINT 1
extern int csp_print_fixpoint(fvalue_t v);
#else
typedef float fvalue_t;
#define FVALUE_IS_FIXPOINT 0
#endif

// Float constants travel as IEEE binary32 bits (ROM format 23), on every
// node; these turn them into the node's own floats and back. Integers only
// (src/csp_fixpoint.c), so the compiler needs no float arithmetic on any part.
extern int32_t  fix_from_ieee(uint32_t b);
extern int      fix_ieee_exact(uint32_t b);
extern uint32_t fix_to_ieee(int32_t q);
extern uint32_t fix_ieee_decimal(uint32_t whole, uint32_t numer, uint32_t denom);
#if FVALUE_IS_FIXPOINT
#define fv_from_ieee(b) ((fvalue_t)fix_from_ieee(b))
#define fv_to_ieee(f)   fix_to_ieee((int32_t)(f))
#else
static inline fvalue_t fv_from_ieee(uint32_t b)
{
    union { uint32_t u; float f; } v;
    v.u = b;
    return v.f;
}
static inline uint32_t fv_to_ieee(fvalue_t f)
{
    union { uint32_t u; float f; } v;
    v.f = f;
    return v.u;
}
#endif

#define op_ADD(y, z)  ((y)+(z))
#define op_SUB(y, z)  ((y)-(z))
#define op_MUL(y, z)  ((y)*(z))
#define op_DIV(y, z)  ((y)/(z))
#define op_REM(y, z)  ((y)%(z))
#define op_BAND(y, z)  ((y)&(z))
#define op_BOR(y, z)   ((y)|(z))
#define op_BXOR(y, z)  ((y)^(z))
// A truth value is 1 or 0, as in C.
#define op_AND(y, z)  ((y)&&(z))
#define op_OR(y, z)   ((y)||(z))
#define op_LT(y, z)   ((y)<(z))
#define op_LTE(y, z)  ((y)<=(z))
#define op_GT(y, z)   ((y)>(z))
#define op_GTE(y, z)  ((y)>=(z))
#define op_EQEQ(y, z) ((y)==(z))
#define op_NEQ(y, z)  ((y)!=(z))
#define op_SLA(y, z)  ((y) << (z))
#define op_SRA(y, z)  ((y) >> (z))
#define op_COMMA(y,z) z

// Float/fixpoint operations - conditional on FVALUE_IS_FIXPOINT
#if FVALUE_IS_FIXPOINT
#define op_FADD(y, z)  FIX_ADD((y), (z))
#define op_FSUB(y, z)  FIX_SUB((y), (z))
#define op_FMUL(y, z)  FIX_MUL((y), (z))
#define op_FDIV(y, z)  FIX_DIV((y), (z))
#define op_FLT(y, z)   (FIX_LT((y), (z)))
#define op_FLTE(y, z)  (FIX_LTE((y), (z)))
#define op_FGT(y, z)   (FIX_GT((y), (z)))
#define op_FGTE(y, z)  (FIX_GTE((y), (z)))
#define op_FEQEQ(y, z) (FIX_EQ((y), (z)))
#define op_FNEQ(y, z)  (FIX_NEQ((y), (z)))
#define op_FNEG(y)     FIX_NEG(y)
#define op_FMOV(y)     (y)
#define op_CVTIF(y)    FIX_FROM_INT(y)
#define op_CVTFI(y)    FIX_TO_INT(y)
#else
#define op_FADD(y, z)  ((y)+(z))
#define op_FSUB(y, z)  ((y)-(z))
#define op_FMUL(y, z)  ((y)*(z))
#define op_FDIV(y, z)  ((y)/(z))
#define op_FLT(y, z)   ((y)<(z))
#define op_FLTE(y, z)  ((y)<=(z))
#define op_FGT(y, z)   ((y)>(z))
#define op_FGTE(y, z)  ((y)>=(z))
#define op_FEQEQ(y, z) ((y)==(z))
#define op_FNEQ(y, z)  ((y)!=(z))
#define op_FNEG(y)     (-(y))
#define op_FMOV(y)     (y)
#define op_CVTIF(y)    ((fvalue_t)(y))
#define op_CVTFI(y)    ((ivalue_t)(y))
#endif

#define op_NOT(y)  (!(y))
#define op_NEG(y)  (-(y))
#define op_MOV(y)  (y)
#define op_BNOT(y)  (~(y))

typedef union {
    ivalue_t i;  // V_INTEGER
    uvalue_t u;  // V_UNSIGNED
    fvalue_t f;  // V_FLOAT
    sindex_t s;  // V_STRING (index into string buf)
    tvalue_t t;  // V_TIMER
    dvalue_t d;  // V_DIGITAL
    avalue_t a;  // V_ANALOG
} value_t;

typedef uint32_t set_group_t;  // bit set element
#define BITSET_GROUP_BITS (8*sizeof(set_group_t))
#define BITSET_GROUPS(size) (((size)+BITSET_GROUP_BITS-1)/BITSET_GROUP_BITS)
#define BITSET_GROUP(i) ((i)/BITSET_GROUP_BITS)
#define BITSET_BIT(i)   ((set_group_t)1 << ((i)%BITSET_GROUP_BITS))

#define bitset_decl(name,size) set_group_t (name)[BITSET_GROUPS(size)]
#define bitset_zero(name) memset(&(name), 0x00, sizeof(name))
#define bitset_set(name,i) (name)[BITSET_GROUP((i))] |= BITSET_BIT((i))
#define bitset_clr(name,i) (name)[BITSET_GROUP((i))] &= ~BITSET_BIT((i))
#define bitset_tst(name,i) (((name)[BITSET_GROUP((i))] & BITSET_BIT((i)))!=0)

// The tok_t and dtok_t enums, generated from utils/syntax.terms together with
// the tables they index (CSP_TOK_TABLE in csp_tok.c, CSP_DECL_TABLE in
// csp_compile.c). They used to live here, with nothing able to check them
// against those tables.
#include "csp_tokens.h"

typedef struct {
    char* ptr;
    int len;
} tstr_t;

typedef union
{
    tstr_t str;
    value_t val;
} tokval_t;

// combined token and value
typedef struct
{
    tok_t    t;
    tokval_t v;
} token_t;

typedef enum {
    OP_NOP = 0,  // nothing
    OP_NOT = 1,     // "!"  x=-y == x=0-y
    OP_BNOT = 2,    // "~"  x=~y =  x=1^y        
    OP_NEG  = 3,     // "-"  x=-y == x=0-y
    OP_MOV  = 4,     // "mov" x=y == x=y
    OP_CVTIF = 5,   // trunc float => integer
    OP_CVTFI = 6,   // cast int to float
    // node - binary operator
    OP_ADD   = 7,     // "+"
    OP_SUB   = 8,     // "-"
    OP_MUL   = 9,     // "*"
    OP_DIV   = 10,     // "/"
    OP_REM   = 11,     // "%"
    OP_SLA   = 12,     // "<<"
    OP_SRA   = 13,     // ">>"    
    OP_LT   = 14,      // "<"
    OP_LTE   = 15,     // "<="
    // `>` and `>=` used to be 16 and 17; the compiler mirrors them into
    // OP_LT/OP_LTE with the operands swapped (see mirror_op / asm_alu), so the
    // numbers came free. 16 is spent again below; 17 is still free.
    OP_TMO   = 16,     // timeout(T): x = the timer's `fired` bit
    // 17 -- FREE
    OP_EQEQ   = 18,    // "=="
    OP_NEQ   = 19,     // "!="
    OP_BAND   = 20,    // "&"
    OP_BOR   = 21,     // "|"
    OP_BXOR   = 22,    // "^"
    OP_AND   = 23,     // "&&"
    OP_OR   = 24,      // "||"

    OP_FNEG   = 25,     // "-"  x=-y == x=0-y
    OP_FMOV   = 26,     // "mov"  x=y
    OP_FADD   = 27,     // "+"
    OP_FSUB   = 28,     // "-"
    OP_FMUL   = 29,     // "*"
    OP_FDIV   = 30,     // "/"

    OP_FLT   = 31,      // "<"
    OP_FLTE  = 32,      // "<="
    // 33, 34 -- FREE, for the same reason as 16 and 17 above.
    OP_LIFH = 33,    // load high 16 of an IEEE float, to the node's float (lz: low = 0)
    OP_FEQEQ = 35,     // "=="
    OP_FNEQ  = 36,     // "!="    
    
    OP_EQ    = 37,     // "="
    OP_RIMP  = 38,     // "<-"    

    OP_RULE = 39,    // "?"
    OP_NEXT = 40,    // "next"

    OP_ENTER = 41,   // enter object
    OP_LEAVE = 42,   // leave object
    OP_NEW = 43,     // #<module> <instance-name>
    OP_LD = 44,      // load register from memory
    OP_LDP = 45,     // load register from memory part
    OP_ST = 46,      // store register to memory
    OP_STP = 47,     // store register to memory part
    OP_STIMP = 48,  // store for <- (reactive assign), same as ST but marks rimp
    OP_CHG = 49,     // r |= dset[ix], check if variable changed
    OP_LI = 50,      // load signed 16-bit constant
    OP_LIU = 51,     // load unsigned 16-bit constant (zero extend)
    OP_LIH = 52,     // load high 16-bit (OR into high bits)
    OP_ARG = 53,     // load argument from register
    OP_CALL = 54,    // function call:
    OP_STI = 55,     // store immediate value to memory (mirror of EQI)
    // A run of identifier text living in the INSTRUCTION pool: this header, then
    // num slots of characters. Executing it JUMPS the payload, which is what
    // makes a segment transparent -- it lands mid-stream because a name is
    // created while code is being generated, and there is no moving it
    // afterwards without renumbering every jump.
    //
    // 17 is a hole (where `>` used to be, before it was mirrored to LT+swap),
    // taken ahead of 60..62 as the note at OP_AVAIL asks.
    OP_SEGMENT = 17,

    OP_INSTATE = 56, // #in <state> block gate: if reg != state, skip block(nxt)
    OP_NINSTATE = 57,// #in A B C OR-chain gate: if reg == state, jump INTO block (nxt)
    OP_SETO = 58,    // point CURRENT at a NAMED object for the next memory access
    OP_SETOX = 59,   // same, but the object number comes from a register (arrays)
    OP_AVAIL = 60,   // SENTINEL, not an opcode: one past the highest number in
		// use. NOT the count any more -- 33 and 34 are holes where `>=`
		// used to be (16 was one until OP_TMO took it, 17 until
		// OP_SEGMENT did), so 58 opcodes occupy 60 numbers and there are
		// FIVE free: those two plus 60..62.
		// (63 is OP_END_MARK.) A new opcode should take a hole first.
		// Printed by print_defines and asserted against OP_END_MARK
		// below. Keep it last.
    OP_END_MARK = 0x3f
} opcode_t;

#define CSP_OPCODE_BITS       6
#define CSP_OPCODE_ARITY_BITS 2 // 0
CSP_STATIC_ASSERT(OP_AVAIL <= ((1 << CSP_OPCODE_BITS)-1), "too many opcodes");

// NOT OPCODES. These two are what op_table_code returns for `>` and `>=`, and no
// instruction is ever built from one: process_op mirrors each into OP_LT/OP_LTE
// with the two operands exchanged and
// csp_instr_alu_t.swap set, because `a > b` IS `b < a` -- so the runtime needs
// no cases for them at all and four encodings come free.
//
// #define and not enum members, deliberately: putting them in opcode_t widens
// the enum's range past 63, and `opcode_t op:CSP_OPCODE_BITS` then warns that
// the field is narrower than its own type -- on every translation unit.
//
// ABOVE the 6-bit field, also deliberately. If the mirror is ever missed the
// value cannot be encoded, and asm_alu refuses instead of truncating into an
// unrelated opcode. They are absent from op_info[] and op_tok[]: nothing may
// index a table with one.
#define OP_GT   64      /* ">"   -> OP_LT,   swapped */
#define OP_GTE  65      /* ">="  -> OP_LTE,  swapped */
/* No float pair: mirror_op runs before float_op, so `>` on floats arrives as
   OP_LT and becomes OP_FLT by the ordinary route. */

// Forward declarations
struct _csp_rt_t;
struct csp_instr;

// 4 bits may be used to describe declaration type
// but decl type from 8-15 are also used as object types
typedef enum {
    DECL_NONE=0,            // emtpy declaration
    DECL_VARIABLE=1,        // 'variable'
    DECL_CONSTANT=2,        // 'constant'
    DECL_MODULE=3,          // 'module'
    DECL_END=4,             // 'end'
    DECL_OBJECT=5,          // module instance
    // Was only the `#states` KEYWORD code (like DECL_IN), never stored. It is
    // now also the stored type: one declaration per state NAME. As a declaration
    // it is SCOPED like one -- a state named inside a module body belongs to
    // that module and numbers from its own base, which is what lets many small
    // objects each carry a state machine without sharing one budget -- and it is
    // stored, rolled back, ROM-baked and EEPROM-persisted by the machinery that
    // already does all four for declarations. No separate state table, no
    // separate image section.
    DECL_STATES=6,
    DECL_IN=7,
    
    // 8-15
    DECL_TIMER=V_TIMER,     // 'timer'
    DECL_DIGITAL=V_DIGITAL, // 'digital'
    DECL_ANALOG=V_ANALOG,   // 'analog'
    DECL_FIELD=V_FIELD,         // 'can'
    DECL_BUFFER=12,         // 'buffer' (heap-backed storage)
    DECL_VIEW=13,           // synthetic bit/byte view into a buffer (Buf[a..b])

    // #route <src> <dst> -- bytes arriving at one buffer go out another, with
    // no rule in between. A rule runs ONCE per cycle and a buffer assignment
    // carries four bytes, so a relay written as rules tops out around 36 B/s
    // whatever the link can do. A route loops, and it chunks by the SINK's
    // size -- which is also the framing that had to be hand-written before,
    // and got written wrong.
    //
    // THE LAST FREE DECL TYPE. decl_t is four bits, 15 is DECL_END_MARK, and
    // this is 14: the next new declaration kind needs the field widened, which
    // is a ROM format change. Spent here deliberately (Tony, 2026-09-09).
    DECL_ROUTE=14,
    DECL_AVAIL,   // SENTINEL, not a decl type: see OP_AVAIL.
    DECL_END_MARK = 0xf
} decl_t;

#define CSP_DECL_TYPE_BITS 4
CSP_STATIC_ASSERT(DECL_AVAIL <= ((1 << CSP_DECL_TYPE_BITS)-1), "too many types");

#define MAKE_RES(r) ((r)-1)
#define GET_RES(rr) ((rr)+1)

#define MAKE_FIELD_LEN(len) ((len)-1)
#define GET_FIELD_LEN(len) ((len)+1)

// A scalar width lives in DECL_COMMON.res and in csp_field_t.len -- both 5 bits
// holding bits-1 -- and a view start bit lives in csp_field_t.bit, 9 bits. Any
// declaration past these wrapped silently and produced a field of the wrong
// width at the wrong place, so the parser refuses instead.
#define MAX_RES_BITS  32    // widest scalar / view a declaration may ask for
#define MAX_VIEW_BIT  511   // highest start bit: the last bit of a 64-byte frame

#define NOTIMEOUT 0xffffffff

typedef struct {
    rostring_t name;     // token name (RODATA)
    uint8_t namelen;
    uint8_t  tok;
    int8_t   code;
    int8_t   arity;
    int8_t   prec;
    int8_t   assoc;
} op_entry_t;

extern const op_entry_t tok_table[] RODATA;
extern const op_entry_t decl_table[] RODATA;

// new instruction format
// general operations OP_ADD ...


// op EQI - compare 8 bit immediate with memory and store in x
#define TINY_BITS 6
#define TINY_MAX ((1 << 5)-1)
#define TINY_MIN (-(1 << 5))
#define MAX_ARRAY_STRIDE ((1u << 6) - 1u)

// Four bytes; see csp_decl_t above for why this says nothing about them.
typedef uint8_t csp_instr_t[4];

// The instruction word must stay a clean 4 bytes: every format has to fit
// INSTR_COMMON(6) + a full index_t(16) leaves 10 bits (BODY_BITS) for any packed
// index. If this fails after a bit-width change, a format overflowed 32 bits.
CSP_STATIC_ASSERT(sizeof(csp_instr_t) == 4, "csp_instr_t must be 4 bytes");
// The opcode field is CSP_OPCODE_BITS wide and OP_END_MARK reserves the top
// value, so the sentinel has to stay below it. Adding one opcode past this is a
// silent overlap with the section terminator -- exactly the kind of thing the
// -w Arduino build would hide.
CSP_STATIC_ASSERT(OP_AVAIL <= OP_END_MARK, "out of opcodes");
CSP_STATIC_ASSERT(OP_END_MARK < (1 << CSP_OPCODE_BITS), "opcode field too narrow");

typedef enum {
    DIR_NONE  = 0x00,
    DIR_IN    = 0x01,
    DIR_OUT   = 0x02,
    DIR_INOUT = 0x03
} pindir_t;

// we may mark declarations as system created using
//   type:CSP_DECL_TYPE_BITS;
//   unsigned sys:1
//
// Declarations come in two shapes, and the split matters because csp_states_t
// packs six name positions across the whole 8-byte declaration -- so whatever is
// NOT in the shared part sits on top of a state name.
//
// DECL_HEADER is what EVERY declaration has: what it is, which way it faces, and
// what it is called. 17 bits. csp_states_t begins with it, which is what makes
// slot 0 and `name` the same bits BY CONSTRUCTION rather than by two field lists
// that happen to line up -- the first of the three bugs this aliasing has cost.
//
// DECL_TYPE_HEADER adds what a VALUED declaration needs: its value type, its
// width, and the register cache. Those five fields are exactly the ones that
// overlap a states block's name2 and name3, and tests/states_layout.c pins down
// which slot each one lands in. Anything added here takes bits from a state
// name; anything added to DECL_HEADER takes them from all six.
// `cont`: this declaration CONTINUES the array declared just above it.
//
// An array occupies one declaration per element (view[] is indexed by
// declaration index -- see st_index -- so elements cannot share one). Only the
// head carries the name; the rest are unnamed copies with this bit set. That is
// what lets the compiler recover an array's LENGTH at a use site without storing
// it: scan forward from the head while the bit holds. One bit instead of a decl
// type (there is exactly one left) or a field csp_variable_t has no room for.
//
// It also tells the listing to print `#variable A[3]` once instead of three
// declarations that all claim to be called A.
//
// It is a NAMED field, not a mask into a `_reserved`: a bit with a meaning
// should read as `d.cont` at every use, and the ROM emitter should write
// `.cont=` so the arm says what it carries. One spare bit is left.
// `local`: a #local -- a named FORMULA, not a variable you can assign.
//
// It is a DECL_VARIABLE with this bit rather than a declaration type of its own,
// for safety as much as for space: a new type would need a new arm in every
// switch over decl types (setup_decl, the ROM emitter, both listings, estimate),
// and a missed arm is the bug this project keeps meeting. As a flag, all the
// existing variable handling applies unchanged and only what cares looks.
//
// What it changes: the formula is evaluated once per cycle by a prologue before
// the rules, and a read in the SAME
// cycle sees it (it has ONE copy, in the DLOCAL region, which both
// directions read and write -- see VIEW_F_LOCAL; until 2026-08 a chain of
// locals lagged one cycle per step, exactly like variables), it gets
// no /state row, its name is not stored at all -- it lists as $N and lives in
// the compiler's define buffer until #end -- nothing outside the module may
// read it, and assigning to it is an error.
//
// It DOES go to EEPROM, and must: a local is a declaration plus the rule that
// computes it, and without the declaration that rule has no target. (This note
// claimed otherwise for a long while. The save/load round trip was always
// correct; the sentence was not.)
//
// This was the last spare bit in the header. Nothing free after it.


// The old name, for the arms that carry a value. Kept because it reads well at
// the top of every one of them and there are a dozen.

// A `#states` name. The name itself is in DECL_COMMON; snum is the value the
// State variable takes and the number OP_INSTATE compares against, so it has to
// match csp_instr_instate_t.imm -- 8 bits, signed there, and 0..2 are the
// reserved INIT/NORMAL/FAILSAFE.
//
// NUMBERED GLOBALLY, BY NAME, from 3. The number belongs to the NAME, not to the
// scope that declared it: with a global `#states on off' at 3 and 4, a module
// that declares `on off' gets 3 and 4 as well, while a module with names of its
// own continues the sequence at 5. That is what makes a name legal in several
// #states blocks, and it is why a duplicate within one block keeps the first
// number rather than taking a second slot.
//
// The `State' VARIABLE is per object -- a.State and b.State are separate storage
// -- and only the numbering is shared. utils/candyspeak_varp.erl depends on both
// halves of that and says so.
//
// (This note used to claim each module was numbered "from 3 again,
// independently". It is not, and nothing ever did that.)
/*
typedef struct PACKED {
    DECL_COMMON;
    unsigned snum:8;       // state number within its scope
} csp_statedecl_t;
*/

// Slots in one states block. Bit fields cannot be indexed, so reading slot k
// goes through the switch below rather than an array -- which is also why the
// count lives here and not as a bare 6 in the loops.
#define CSP_STATES_PER_DECL 6




// A declaration is EIGHT BYTES and nothing here says which bit means what --
// utils/layout.terms does, and gen/csp_layout.h is the only way in. Opaque on
// purpose: while this was a union of bit-field structs, any site could name a
// field and gcc's packer was back in charge of the ROM format. Now it cannot
// compile.
// A struct and not uint8_t[8]: csp_get_decl returns one BY VALUE, and an array
// can be neither returned nor assigned. NOT packed -- a struct of uint8_t is
// already alignment 1, so PACKED would say nothing and only invite the
// unaligned-access trouble it has caused here before.
typedef uint8_t csp_decl_t[8];

// The union it used to be, under its own name and for ONE purpose: the layout
// tests compare the generated accessors against it field by field, which needs
// both sides. Nothing in src/ or port/ may use it -- and since csp_decl_t is
// not this type, nothing accidentally can.

// The generated record accessors (utils/layout.terms). HERE and not further
// down: csp_decl_t and csp_instr_t are both defined by this point, ro_byte --
// which the _ro half is built on -- is defined far above, and instr_next below
// is the first thing that reads a field.
#include "csp_layout.h"


// Name position of slot k in a states block, 0 when the slot is padding. Slot 0
// is DECL_COMMON's `name` -- csp_states_t lines its first three fields up with
// DECL_COMMON on purpose -- so anything reading `d.name` sees the block's first
// state and nothing has to special-case it.
// SLOT k STARTS AT BIT 8 + k*NAMEID_BITS. The fields are regular -- probed, not
// assumed; tests/states_layout.c is what holds them to it -- and that regularity
// is what lets ONE routine replace six.
//
// It used to be a six-armed switch, inline, and on an AVR that is six
// read-modify-writes of a 9-bit field at a NON-BYTE-ALIGNED offset: 298
// instructions in add_state, of which ~94 were andi/or/ldd/std/lsr/bst/bld/swap
// and only 11 were calls. The read side cost 202 bytes on its own, for a switch
// that only extracts a field.
//
// Bit at a time is slower and much smaller, which is the trade this is for --
// and it runs once per state at boot, not in a cycle.
#define CSP_STATES_BIT0 8

// The slots are WORDS now: csp_states_slot reads one and
// csp_states_set_slot writes one, both by declaration INDEX -- see
// utils/words.terms. The pointer form is gone with its last caller.

// Write slot k. The counterpart to the reader above, and the only place a slot
// is assigned -- a states block must never be filled through DECL_COMMON, whose
// `vt` and `res` fields sit on top of name2 and name3.


typedef enum {
    ERR_OK = 0,
    ERR_SYNTAX,
    ERR_TOO_MANY_TOKENS,
    ERR_TOO_MANY_DEFINES,
    ERR_NO_DEFINES,
    ERR_LOCAL_SCOPE,
    ERR_RESERVED_NAME,
    ERR_STRING_SPACE_EXHUSTED,    
    ERR_TOO_MANY_DECLARATIONS,
    ERR_TOO_MANY_INSTRUCTIONS,
    ERR_TOO_MANY_OBJECTS,
    ERR_MODULE_NOT_DECLARED,
    ERR_TOO_MANY_STATES,    
    ERR_STATE_NOT_DECLARED,
    ERR_END_MISMATCH,
    ERR_NOT_A_MODULE,
    ERR_NOT_A_BUFFER,
    ERR_OBJECT_NOT_DECLARED,
    ERR_VARIABLE_NOT_DECLARED,
    ERR_FIELD_NOT_FOUND,
    ERR_FUNCTION_DOES_NOT_EXIST,
    ERR_INTERNAL_ERROR,
    ERR_FUNCTION_ARGUMENT_TYPE_MISMATCH,
    ERR_ALREADY_DEFINED,
    ERR_NAME_TOO_LONG,
    ERR_BAD_RULE_RANGE,
    ERR_NO_SUCH_RULE,
    ERR_CANNOT_SAVE,
    ERR_CANNOT_LOAD,
    ERR_NUMBER_RANGE,
    // A dotted literal that is not an IPv4 address: `1.2.3`, `1.2.3.4.5`, or a
    // part above 255. Distinct from ERR_NUMBER_RANGE because the number is not
    // the thing that is wrong -- the SHAPE is, and "number out of range" would
    // send the reader looking at the wrong end of it.
    ERR_BAD_IPV4,
    // The arena could not hold the program's derived tables (view, heap, buffer
    // table, reactive graph). Distinct from ERR_TOO_MANY_DECLARATIONS, which is
    // about a COUNT hitting an encoding limit: this one is about bytes, and it
    // is what a `#buffer` too large for the board reports.
    ERR_OUT_OF_MEMORY,
    // The only RUNTIME error in this enum: an array index evaluated outside the
    // array (OP_SETOX). Every other entry is raised while parsing or rebuilding,
    // where there is a line to blame; this one is raised mid-rule, so it is
    // sticky (csp_set_error keeps the first) rather than reported per cycle.
    ERR_INDEX_RANGE,
    // A rule tried to assign to a #local. The name resolves fine -- it is what
    // it MEANS that is wrong -- so this cannot be reported as an unknown
    // variable without sending the reader looking for a typo.
    ERR_ASSIGN_TO_LOCAL,
    ERR_ASSIGN_TO_PARAM,
    ERR_PARAM_SHAPE,
    // A #module/#in/#when that reached the end of the file with no `#end`.
    // Raised where the FILE ends, and names the line the block opened on --
    // which is the only useful place to point, because everything after it was
    // quietly swallowed into a block that never closed.
    ERR_BLOCK_OPEN,
    // One #in/#when/#module more than CSP_MAX_BLOCK deep. It used to say "end
    // mismatch", about an #end nobody had written yet.
    ERR_BLOCK_DEPTH,
    // More interrupt sources than the pending word has bits. Not a syntax
    // error: it is raised while arming, where the count is first known.
    ERR_TOO_MANY_EVENTS,
    ERR_TOO_MANY_PARTS,
    ERR_MODULE_TOO_LONG,
    ERR_NO_IMPORT,
    ERR_IMPORT_WHERE,
    ERR_IMPORT_MISSING,
    ERR_LOCAL_IN_UNBOUND,
    ERR_LOCAL_IN_WHERE,
    ERR_SMS_OWNERS,
    ERR_ONEWIRE_ROM,
    ERR_EP_PARAM,
    ERR_HOLE,         // `_': a part not written yet (caned) -- never compiled
    ERR_BAD_CHAR,     // a character no token starts with
    // `Buf[Lo..Hi]` with an end that is not a constant. One byte can be chosen
    // at run time (`Buf[Pos]`, OP_SETOX in bits mode), but a range's WIDTH is
    // the view's, and a view is built at compile time.
    ERR_INDEX_NOT_CONST,
    // More pending operands or operators than MAX_PARSE_STACK_DEPTH: a call
    // with a dozen arguments, parentheses a dozen deep. It used to overrun
    // the parser's stack arrays.
    ERR_EXPR_DEPTH,
    // `[i=0..4] ...': i is a name the program already has. An expansion's
    // name that quietly meant the variable would be a wrong program.
    ERR_FOR_SHADOW,
    // A bound or a filter of `[i=a..b, ...]' that is not a constant.
    ERR_FOR_CONST,
    // A --sim file naming the program's own state, or writing its output.
    ERR_SIM_NAME,
    ERR_SIM_WRITE,
    // set_fault/clear_fault outside a simulation; a mode that is none.
    ERR_SIM_ONLY,
    ERR_FAULT_MODE,
} csp_err_t;

// parser state, save state before parse
// so that restore may be possible on error
typedef struct PACKED {
    index_t nn;                  // number of instructions
    index_t nd;                  // number of decls
    index_t nq;                  // number of objects
    index_t ns;                  // number of states
    uint16_t strp;               // string table position in BYTES (grows up)
    // How many strings are in the table. A string HANDLE is an index into this
    // count -- handle N is the Nth string -- so this is also the next handle to
    // hand out. Kept alongside strp rather than derived, because new_string
    // needs it on every allocation; anything that moves strp from the outside
    // (ROM load, EEPROM load, /clear, an undo) calls csp_str_recount instead.
    uint16_t nstr;
    uint16_t err_strp;           // error scratch cursor (grows down from CSP_ERR_STR_BYTES)
    uint16_t line;               // line number when parsing    
    csp_err_t err;               // error code
    uintptr_t err_args[3];       // error arguments for printf
} csp_pstate_t;

// Full parse mark: csp_pstate_t plus every cursor a parse mutates that does
// not live in it. Rewinding nn/nd/nq/ns/strp un-writes the emitted code
// implicitly, but the module/state cursors would survive a failed line and
// swallow everything typed after it into a module that never gets its #end.
typedef struct {
    csp_pstate_t ps;
    index_t  mdef;               // module being defined
    int      ent;                // entry op of that module
    int      sdef;               // state being defined
    index_t  in_marker;          // pending OP_INSTATE gate
    uint8_t  blk_depth;          // open #in/#when blocks
    xindex_t save_sx;            // sx saved across the module body
    xindex_t sx;                 // state variable
    index_t  cur;                // current module index
    index_t  n_rule_emit;        // rules emitted so far
} csp_pmark_t;

// Function pointer types
typedef value_t (*csp_func_fn)(struct _csp_rt_t* st, uint16_t type,
			       value_t* args, uint8_t nargs);

typedef int (*csp_const_fn)(struct _csp_rt_t* st, const char* name, int len,
			    value_t*, vtype_t*);

// csp_func_t.flags bits (packed; a whole byte so ro_byte(&e.flags) works)
#define FUNC_PURE   0x01        // side-effect free
#define FUNC_RONAME 0x02        // .name points to a rochar (RODATA) string

// Is a func table in ROM? Builtin is compile-time (RODATA on AVR); user funcs
// pass a flag to csp_set_ufuncs. On the host RODATA==RAM so this is always 0
// and the rom-aware readers collapse to plain access.
#if defined(__AVR__)
#define BUILTIN_ROM 1
#else
#define BUILTIN_ROM 0
#endif

// Function table entry
typedef struct {  // not packed?
    const char* name;
    uint8_t namelen;
    uint8_t arity;              // number of arguments (0-4)
    uint8_t flags;              // FUNC_PURE | FUNC_RONAME
    uint8_t rtype;              // return type
    uint16_t argtypes;          // argument types MAKE_TYPEx
    csp_func_fn fn;             // function to call
} csp_func_t;

typedef struct
{
    reg_t   free_regs[MAX_REGS];
    index_t rmap[MAX_REGS];
    int top;
    int temp_top;
    int pin_top;
} reg_allocator_t;

// Tokenizer + parser state. See csp_rt_t.cs for why it lives inside the runtime
// struct rather than beside it.
// One open block. `#in` and `#when` share the stack, so this carries which kind
// it is and everything its `#end` has to put back.
typedef enum { BLK_IN = 0, BLK_WHEN = 1, BLK_MODULE = 2, BLK_ELSE = 3 } blk_kind_t;

typedef struct {
    index_t mark;                // the gate instruction, patched at #end
    uint16_t line;               // source line it was opened on -- for the
				 // "never closed" report, which is useless
				 // without it: the END is where you notice, the
				 // OPENING is where the mistake is
    uint8_t kind;                // blk_kind_t
    int8_t  sdef;                // state context to restore when this closes
    uint8_t n_sdef;
    uint8_t sdefv[MAX_IN_STATES];
    uint16_t def_mark;           // def_used when it opened: #end rolls the
				 // #local names declared inside back to here,
				 // which is where their scope ends
} csp_block_t;

typedef struct {
    reg_allocator_t* ap;         // register allocator
    int ev;                      // eval variables when ev=1
    int sdef;                    // current state (compile time); sdefv[0], -1=none
    uint8_t sdefv[MAX_IN_STATES];// states of the current #in block (OR-list)
    uint8_t n_sdef;              // number of states in sdefv (1 = plain #in <s>)
    uint8_t rule_implicit;       // next OP_RULE is a bare NORMAL+ rule (list bare)
    index_t in_marker;           // instr index of the pending OP_INSTATE block
                                 // gate (the terminating INSTATE of the OR-chain;
                                 // patched with the skip distance at #end)
    // Open blocks, innermost last. ONE stack for `#in` and `#when` both: `#end`
    // closes the group that opened last, and with a counter per kind it closed
    // the wrong one -- `#when X / #in Idle / ... / #end` shut the #when and left
    // the #in open, silently swallowing every line after it.
    //
    // Each entry carries the enclosing STATE CONTEXT as well as the gate,
    // because `#in` sets sdef/sdefv for the rules inside it and the block around
    // it needs its own back when this one closes. A `#when` changes none of
    // that; it saves and restores the same fields anyway, so the pop is one path
    // rather than two.
    csp_block_t blk[CSP_MAX_BLOCK];
    uint8_t blk_depth;
    // The INSTATE of the last `#in INIT` block a DECLARATION emitted, +1 (0 =
    // none), so consecutive declarations share one gate instead of one each.
    // See asm_decl_init -- which also explains why no separate "is it still the
    // last thing emitted" flag is needed.
    index_t dinit_mark;
    // xindex_t: inside a module body this is that module's own State, which is
    // CURRENT-relative -- an index_t would drop the selector on assignment.
    xindex_t save_sx;            // save sx during module parse
    xindex_t sx;                 // state variable being parsed against; inside a
                                 // module it is that module's own State
    uint8_t no_state;            // #module: do not give it a State of its own.
                                 // See csp_parse_module -- a data-only namespace
                                 // has nothing to name a state for.
    index_t mdef;                // module being defined
    csp_pmark_t mod_mark;        // parse mark taken at #module: a failure before
                                 // #end rewinds the whole module, so the lines
                                 // after it are not silently absorbed into a
                                 // module that can never be closed
    int     ent;                 // entry op of module in st->instr
#if defined(CSP_HAVE_IMPORT)
    // An #import the compiler has read and the port has not yet loaded. The
    // compiler cannot load it itself: it sits inside csp_parse, which is not
    // re-entrant, and the file system belongs to the port. So the line leaves
    // the request here and whoever called csp_parse runs csp_import_run.
    uint8_t imp_pending;
    char    imp_root[CSP_IMPORT_ROOT];  // "" for a bare name or a quoted path
    char    imp_path[CSP_IMPORT_PATH];
    uint8_t imp_quoted;                 // the path was a "string"
#endif
    // temp var list during <- parsing (own scratch, set by csp_rt_init).
    // xindex_t: an entry becomes an OP_CHG on the variable, and `x <- safe.a`
    // has to watch safe's field, not the module template's.
    xindex_t  var_buf[MAX_VARREFS];
    xindex_t* var;
    index_t   nvar;
    int      rimp;               // 1 if parse_expr is in RHS in <-
    // Pending array subscript, the compile-time mirror of the runtime's one-shot.
    // `A[expr]` evaluates the index into a register and then the ACCESS is
    // emitted by the ordinary path, so the two facts the SETOX needs -- which
    // register, how long the array is -- have to survive the gap. asm_seto is the
    // single funnel every mem instruction passes through, so it is what consumes
    // them, exactly where OP_SETO is emitted for a named object.
    //
    // NOTHING PENDING IS arr_len == 0, not a -1 in arr_reg: csp_rt_init memsets
    // the struct and writes back only the fields whose default is non-zero, so a
    // -1 sentinel would need its own store AND would be wrong for every path
    // that rebuilds the state without going through that line. A declared array
    // is at least one element (csp_parse_variable refuses 0), so a zero length
    // cannot mean anything else.
    uint8_t  arr_reg;            // register holding the element index
    uint16_t arr_len;            // element count; 0 = no subscript pending
    // 0: the subscript picks an array element. Otherwise it picks a byte of a
    // buffer (`Frame[BytePos]`), and this is the stride in bits -- the SETOX
    // goes out in bits mode. Set with arr_len, by arm_subscript.
    uint8_t  arr_bits;
    // The #local whose OWN formula is being compiled, +1 so a zeroed struct
    // means "none" (declaration index 0 is a real one). coerce_assign refuses an
    // assignment to any other local; this is what lets the declaration emit the
    // single assignment that defines it.
    index_t  local_def;
    // A SIMULATION is being compiled (--sim): the program's declarations are
    // the ones below this. It sees the program through its pins only -- writes
    // its inputs, reads its pins -- and its rules run in every state. 0: none.
    index_t  sim_base;
} csp_cstate_t;

// Everything that only matters while a CYCLE runs: the evaluator's registers,
// the settle/quiesce flags the loops read, and the reactive scheduler. Grouped
// for the same reason csp_cstate_t is -- so it is visible when the compiler or
// the command layer reaches into exec state, and so the two halves of the
// runtime stop sharing one flat namespace.
//
// Like cs it stays INSIDE csp_rt_t: the evaluator reads decls and writes the
// heap, both reached through st. The struct is a named surface, not a boundary
// you can pass on its own.
typedef struct {
    value_t reg[MAX_REGS];       // register area
    value_t arg[MAX_ARGS];       // loaded before call
    uint32_t update;             // update counter
    uint32_t wait_ms;            // sleep time or NOTIMEOUT
    int8_t   anyd;               // CSP_TRUE|CSP_FALSE: the cycle changed something
    unsigned seed_all:1;         // 1 during the first cycle: OP_CHG reads true so
                                 // every <- binding fires once and seeds a value
    unsigned sweep:1;            // full sequential sweep (OP_NEW/LEAVE enter/leave)
    unsigned anye:1;             // eset or cset has a bit set
    // Pending one-shot OP_SETO: the executing object number PLUS ONE, so 0 means
    // nothing is pending. The next instruction runs with cur/cbase pointed at the
    // named object, and eval_op's tail puts this back.
    uint8_t  sobj;
    // Pending one-shot OP_SETOX in BITS mode: how far the next buffer view is
    // moved, in bits (`Frame[BytePos]`). 0 = nothing pending. heap_base adds
    // it; eval_op's tail clears it with sobj.
    uint16_t bshift;
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    index_t* rule_ip;            // ordinal -> instruction index (own alloc, n_rule)
    // ordinal -> State membership mask (0 = ungated). The mask's WIDTH is the
    // only cap on how many States a `#in` gate can tell apart -- see
    // csp_gate_mask_t / MAX_GATE_STATES.
    csp_gate_mask_t* rule_state;
    index_t  n_rule;             // rule bodies (ROM + RAM); 0 until csr has run
    set_group_t* pending[2];     // own allocation, pending_cap bits each
    uint32_t pending_cap;        // key space in bits = n_rule << obj_shift
    uint8_t  obj_shift;          // object field width: ceil(log2(nq+1))
    uint8_t  gen;                // which set csp_enq fills (the other is running)
    index_t  graph_n;            // node count the graph currently covers
    index_t* idg;                // in-degree per decl                   [graph_n]
    index_t* ofs;                // edge offset per decl                 [graph_n+1]
    index_t* edg;                // back edges (decl -> rules)           [ofs[graph_n]]
#endif
} csp_estate_t;

typedef enum { DIN = 0, DOUT = 1 } dio_t;

// (state_t and the image's state section are gone as of format v10: a state is a
// DECL_STATES declaration, so it is stored, CRC'd, ROM-baked and EEPROM-
// persisted by the declaration machinery. See add_state.)

// The section pointers of one image, derived from its base. The runtime never
// names an image's struct type -- it takes the base and works in offsets, so
// the same code loads rom, a FAILSAFE, or a copy someone flashed onto a spare
// page. Two ways to fill it in: from the header (fast) or by walking the
// section prologues (when the header is the casualty).
typedef struct {
    const char*        str;
    const csp_decl_t*  decl;
    const csp_instr_t* instr;
    const index_t*     idg;
    const index_t*     ofs;
    const index_t*     edg;
} img_p_t;


// The image type for ONE program. The generator knows every count, so it stamps
// them in here and the COMPILER does the layout -- which is what keeps the
// byte-CRC honest. Sizes are the emitted lengths, trailers included:
//   NSTR   = n_str + 3     (0xFF sentinel + 2-byte crc)
//   NDECL  = n_decl + 1    (DECL_END_MARK)
//   NINSTR = n_instr + 1   (OP_END_MARK)
//
// aligned(4) on the object matters: the header is PACKED, so without it the
// struct's own alignment would come from index_t (2) and every section start
// could land on a 2-boundary.
// The P* are the padding the generator worked out (CSP_PAD16 at each
// section's end, CSP_PAD4 after the last).
#define CSP_IMAGE_TYPE(tname,NSTR,PSTR,NDECL,PDECL,NINSTR,PINSTR,NIDG,PIDG,NOFS,POFS,NEDG,PEDG) \
    typedef struct {                                                    \
        csp_image_header_t hdr;                                         \
        csp_sect_t  s_str;                                              \
        char        str[NSTR];                                          \
        uint8_t     _pad_str[PSTR];                                     \
        csp_sect_t  s_decl;                                             \
        csp_decl_t  decl[NDECL];                                        \
        uint8_t     _pad_decl[PDECL];                                   \
        csp_sect_t  s_instr;                                            \
        csp_instr_t instr[NINSTR];                                      \
        uint8_t     _pad_instr[PINSTR];                                 \
        csp_sect_t  s_idg;                                              \
        index_t     idg[NIDG];                                          \
        uint8_t     _pad_idg[PIDG];                                     \
        csp_sect_t  s_ofs;                                              \
        index_t     ofs[NOFS];                                          \
        uint8_t     _pad_ofs[POFS];                                     \
        csp_sect_t  s_edg;                                              \
        index_t     edg[NEDG];                                          \
        uint8_t     _pad_edg[PEDG];                                     \
    } __attribute__((aligned(4))) tname

// The generator computes the offsets ITSELF -- it must, because crc_hdr covers
// them and a CRC cannot be taken over values only the C compiler knows. These
// assert that the compiler agrees with that arithmetic. If the two ever diverge
// the BUILD fails instead of the image being quietly wrong.
#define CSP_IMAGE_CHECK(tname,OSTR,ODECL,OINSTR,OIDG,OOFS,OEDG,SZ)         \
    CSP_STATIC_ASSERT(offsetof(tname,str)    == (OSTR),   "ofs_str");      \
    CSP_STATIC_ASSERT(offsetof(tname,decl)   == (ODECL),  "ofs_decl");     \
    CSP_STATIC_ASSERT(offsetof(tname,instr)  == (OINSTR), "ofs_instr");    \
    CSP_STATIC_ASSERT(offsetof(tname,idg)    == (OIDG),   "ofs_idg");      \
    CSP_STATIC_ASSERT(offsetof(tname,ofs)    == (OOFS),   "ofs_ofs");      \
    CSP_STATIC_ASSERT(offsetof(tname,edg)    == (OEDG),   "ofs_edg");      \
    CSP_STATIC_ASSERT(sizeof(tname)          == (SZ),     "image size")

// Register an image with the LINKER, so a firmware that carries several can
// enumerate them. The section name has no leading dot, which is what makes GNU
// ld generate __start_/__stop_ symbols for it -- no linker script needed.
// Verified on host gcc, avr-gcc 4.8.1 and arm-none-eabi 7.2.1, all surviving
// Arduino's -ffunction-sections -fdata-sections -Wl,--gc-sections.
//
// The entries are ADDRESSES of image objects, and the array is const ALL THE WAY
// -- the pointer as well as what it points at. Without the second const the
// object is writable, gcc emits `csp_images` as a writable section, and the
// linker -- which has no entry for this name in any of the platform scripts, so
// it places it as an orphan -- puts it in RAM right after .data. It then falls
// OUTSIDE __data_start__/__data_end__, so the startup copy never initialises
// it, and outside .bss, so nothing zeroes it either: the entry read back
// whatever was in RAM at power-on. It also pushed .bss along, which is where
// "changing start of section .bss by 4 bytes" came from.
//
// Const all the way makes it read-only, so it lands in flash with the rest of
// the image it names -- initialised, and costing no RAM.
//
// THAT IS TRUE ON ARM AND FALSE ON AVR, and the difference is not the
// qualifier, it is that AVR has two address spaces. A read-only orphan lands in
// FLASH; the code above reads the array as DATA; and a 16-bit data address
// cannot name a flash address on a part with more than 64 kB of it. Reading it
// with pgm_read_word instead does not help either, because LPM reaches the
// first 64 kB and the section lands past that on exactly the images big enough
// to care. Both AVR placements were measured and both are wrong -- see the
// CSP_NO_IMAGE_REGISTRY block in csp_config.h, which is why every AVR build
// takes the switch below.
// CSP_NO_IMAGE_REGISTRY drops the custom section entirely. The registry answers
// "what did this build LINK", which only /images and csp_find_image ask -- the
// firmware's own image is reached through `rom_image`, so a board without the
// registry still loads and runs its ROM exactly as before.
//
// It exists because `csp_images` is an ORPHAN section: no linker script on any
// of these platforms names it, so where it lands is a heuristic that differs by
// ld version and by script. That is a lot of link-time behaviour to depend on
// for a convenience, and this is the switch that takes it out of the picture
// when a board will not boot.
#if defined(CSP_NO_IMAGE_REGISTRY)
#define CSP_REGISTER_IMAGE(base_sym) extern int base_sym##_no_registry
#else
// Mach-O (macOS) names a section by segment AND section, and has no
// __start_/__stop_ symbols: its linker gives the bounds under names of its
// own, which the asm labels below bind to the ones the runtime reads. The
// pointers need relocating, so the segment is __DATA, read-only or not.
#if defined(__APPLE__)
#define CSP_IMAGES_SECTION "__DATA,csp_images"
#else
#define CSP_IMAGES_SECTION "csp_images"
#endif
#define CSP_REGISTER_IMAGE(base_sym)                                    \
    static const uint8_t* const base_sym##_reg                          \
	__attribute__((section(CSP_IMAGES_SECTION), used)) =            \
	    (const uint8_t*)&base_sym

#if defined(__APPLE__)
extern const uint8_t* const __start_csp_images[]
    __asm("section$start$__DATA$csp_images");
extern const uint8_t* const __stop_csp_images[]
    __asm("section$end$__DATA$csp_images");
#else
extern const uint8_t* const __start_csp_images[];
extern const uint8_t* const __stop_csp_images[];
#endif
#endif

// A fixed-type handle on an image whose struct type the runtime cannot name --
// every image has its own type, because the counts differ. The runtime does not
// care what that type is: it takes the base and works in offsets from there.
typedef struct {
    const uint8_t* base;
} csp_image_ref_t;

// One RAM arena holds everything that used to be fixed struct arrays: the parse-
// time code (instr[]/decl[]) plus the rt_start-derived tables (heap, view, buf,
// dset/inq bitsets, reactive graph). Moving them off the struct keeps sizeof
// (csp_rt_t) tiny, so widening the index bits only grows this one block, not the
// struct. Each region is 8-aligned (CSP_A8) so region starts stay aligned when
// bump-allocated in order. These macros are the single source of truth for both
// csp_mem_init and the static-buffer backend default.
#define CSP_A8(n) (((size_t)(n) + 7) & ~(size_t)7)

// How many decls a host build PROVISIONS for, which is not the same thing as how
// many the encoding can address. MAX_DECLS is 32768 since the index lost its
// object field, and reserving that many csp_decl_t is a quarter of a megabyte of
// static buffer for a ceiling no program approaches. The encoding still allows
// 32768 -- a malloc/claim arena (CSP_ARENA_MALLOC, which every build in this tree
// uses) is bounded by the claim, not by this.
#define CSP_PROVISION_DECLS 2048

#define CSP_ARENA_INSTR_BYTES CSP_A8(MAX_INSTRS * sizeof(csp_instr_t))
#define CSP_ARENA_DECL_BYTES  CSP_A8(CSP_PROVISION_DECLS * sizeof(csp_decl_t))
// The worst case: every instruction AND every declaration index in use at once.
#define CSP_ARENA_CODE_BYTES  (CSP_ARENA_INSTR_BYTES + CSP_ARENA_DECL_BYTES)

// Physical size of the shared double-ended instr+decl pool. On host (plenty of
// RAM) it is the full worst case, so capacity is unchanged. On a RAM-constrained
// microcontroller it is capped well below MAX_INSTRS+MAX_DECLS: the index bits can
// still address up to MAX_* each, but their COMBINED bytes must fit this pool
// (mem_fits) -- which is exactly the point, few programs need both maxed. Override
// with -DCSP_CODE_BUDGET=<bytes> to tune per board.
#ifndef CSP_CODE_BUDGET
#if defined(__AVR__)                        // 2K part: the pool is the RAM budget
#define CSP_CODE_BUDGET  CSP_A8(512)
#elif defined(ARDUINO)                      // SAMD21 (mkrzero/cpx) and similar ARM
#define CSP_CODE_BUDGET  CSP_A8(12*1024)
#else                                        // host: full worst case
#define CSP_CODE_BUDGET  CSP_ARENA_CODE_BYTES
#endif
#endif

// Stack CandySpeak keeps clear of the arena, measured on a mega2560.
//
// The arena grows RAM declarations DOWN from its top; the stack grows DOWN from
// RAMEND toward that same top. This is the gap between them. Too small and the
// stack overwrites the newest declarations SILENTLY -- which caused, across a
// three-day hunt: blank /list lines, a false "setup failed: out of memory" (the
// deep csp_rebuild corrupted its own estimate/mid state, not a real shortage),
// and reboot loops (the stack reached a return address).
//
// 512 was a guess and far too low: /memory's `margin` row measured the stack
// reaching 919 bytes PAST a 512 reserve into the arena (deepest point: push_imm,
// in the expression parser). 2048 puts margin at +617 with the cpx.csp ROM and
// leaves the arena big enough (~4080 bytes; cpx needs <3000). WATCH the margin
// row when a program parses deeper (modules, long nested expressions) -- it is
// the live check that 2048 still holds. Override with -DCSP_STACK_RESERVE=<n>.
#ifndef CSP_STACK_RESERVE
#define CSP_STACK_RESERVE 2048
#endif

#ifndef CSP_RAM_RESERVE
#define CSP_RAM_RESERVE 0
#endif

// Gap left between the code growing in from each end and the derived tables in
// the middle, so a handful of adds at the prompt fit without a re-layout.
#ifndef CSP_SCRATCH
#define CSP_SCRATCH 64
#endif

// Everything derived from the program is sized to actual (own allocations), NOT
// reserved at MAX_* worst case: graph (idg/ofs/edg) + inq + queue (csp_csr),
// buffer table + heap + view + dset (csp_rt_start, from csp_estimate). Only the
// shared code pool (instr/decl) stays pre-reserved in this arena.
#define CSP_ARENA_BYTES (CSP_CODE_BUDGET)

// How many typed lines /undo can take back. Eight bytes each, so the default is
// 64 bytes of the runtime struct -- nothing on a board with kilobytes of pool,
// and worth turning down to 1 on one with a few hundred.
//
// Sized by what the build can DO, like CSP_DEFINE_BYTES: an exec-only node has
// no parser, so no line was ever typed into it and there is nothing to take
// back. The ring was 66 bytes of a part that has 2048, for a command that
// could not be reached -- csp_repl.c compiles the whole feature out, but .bss
// is not garbage-collected per field and the struct carried it anyway.
//
// A rexec node takes no lines either, but it takes PATCHES, and each is a mark:
// a few, for taking back the last patches before /save.
#ifndef CSP_UNDO_DEPTH
#if defined(CSP_REXEC) && !defined(CSP_REXEC_SLIM)
#define CSP_UNDO_DEPTH 4
#elif defined(CSP_EXEC_ONLY)
#define CSP_UNDO_DEPTH 0
#else
#define CSP_UNDO_DEPTH 8
#endif
#endif

// Where the four bump cursors stood before a line was accepted. Taking the line
// back means putting them here again -- see cmd_undo, which is cmd_clear with a
// nearer floor.
typedef struct {
    index_t nn;                 // instructions
    index_t nd;                 // declarations
    index_t strp;               // string table bump cursor
    index_t nq;                 // pending queue
} csp_undo_t;

typedef struct _csp_rt_t
{
    // --- HOT BLOCK: the first 64 bytes ---------------------------------
    // AVR reaches a struct member with `ldd Rd, Z+q` only for q <= 63. Past
    // that every single access has to build a 16-bit address first (movw +
    // subi + sbci, six bytes) before it can load anything. csp_rt_t is 1400
    // bytes, so which members live down here is a code-size decision, not a
    // cosmetic one -- these are the ones the runtime touches most, ranked by
    // uses per byte. The static assert below keeps the block inside the
    // window; adding a member here without checking just pushes the last one
    // out and quietly costs what it was put here to save.
    csp_pstate_t ps;             // parse state (counts, error, line)
    csp_rpair_t* route;
    index_t    nroute;
    csp_buf_t*  buf;              // buffer table (own alloc, sized to estimate)
    index_t    nbuf;              // number of buffers allocated
    uint8_t*   heap[2];           // heap[DIN] = block base, heap[DOUT] = base + half
    index_t rom_nd;              // # ROM decls   (RAM decl base)
    index_t rom_nn;              // # ROM instrs  (RAM instr base)
    csp_cstate_t* cs;
    uint8_t cur;                 // current object number (0 = global)
    uint16_t set_used;           // bytes of settings[] in use
    index_t cbase;
    // The GLOBAL State, fixed once the runtime has one. cs->sx is a parse-time
    // cursor -- between #module and #end it points at the module's own State,
    // CURRENT-relative -- so anything that runs on a CYCLE, while a module may
    // be half typed at the prompt, has to use this instead. Deliberately not in
    // csp_pmark_t: a parse rollback must not move it.
    // (no state table: states are DECL_STATES declarations, see add_state)
    index_t gsx;
    set_group_t* dset;            // mark decl updated during cycle (own alloc, view_cap bits)
    csp_view_t* view;             // per-leaf view (own alloc, sized to estimate)
    index_t nio;                 // number of device entries
    // --- end hot block ---------------------------------------------------
    // Everything below this line costs six extra bytes of address arithmetic
    // per access on AVR. See the assert under csp_rt_t for what enforces it.
    // es is 91 bytes -- it cannot fit in the block, and making it a POINTER into
    // the block measured WORSE (mega_bare +106, uno_bare +56): gcc already
    // hoists `st + offsetof(es)` into a register across a function, and loading
    // a pointer out of RAM costs more than the arithmetic it replaces. Left a
    // member deliberately; see doc/AVR_CODE_SIZE.md.
    csp_estate_t es;


    // RAM code arena (allocated once in csp_rt_init via csp_mem_init). instr[] and
    // decl[] share ONE double-ended pool of CSP_CODE_BUDGET bytes: instructions
    // grow UP from the base (ram_instr[0..]), declarations grow DOWN from the top
    // (ram_decl[0], [-1], [-2] ...). They meet in the middle -- mem_fits() rejects
    // an add once instr_bytes + decl_bytes would exceed mem_limit, so the split is
    // dynamic (a program with few decls may use more of the pool for instrs, and
    // vice versa) instead of reserving MAX for each end. See doc/MEMORY_LAYOUT.md.
    uint8_t*    mem;                     // arena base (malloc'd or static)
    size_t      mem_size;                // physical arena size in bytes
    size_t      mem_limit;               // usable byte budget for instr+decl (<=
					 // CSP_CODE_BUDGET); the binding cap on how many
					 // instructions/declarations fit. Set from
					 // csp_mem_init(size); -m on linux shrinks it.
    csp_instr_t* ram_instr;              // -> pool base, grows up
    csp_decl_t*  ram_decl;               // -> pool top slot, indexed DOWN (ram_decl[-local])
    // Everything derived from the program is bump-allocated from the MIDDLE of
    // the same pool -- between the instructions growing up and the declarations
    // growing down -- and laid out fresh on every csp_rebuild. So there is
    // nothing to free, no heap, no fragmentation: the whole runtime is one block,
    // which is what lets this run on a target with no malloc at all.
    // A scratch gap is left at each end so a few adds at the prompt do not have
    // to shove the middle around; mem_fits() keeps the ends out of it.
    size_t mid;                          // bump cursor (offset into mem)
    size_t mid_base;                     // where the middle starts (after instr+scratch)
    size_t mid_end;                      // where it must stop (before decl+scratch)
    uint8_t mid_full;                    // 1 = a request did not fit
    // 1 = THE DERIVED TABLES ARE VOID: the code growing in from an end has
    // reached them since the last layout. They are DERIVED, so they yield to
    // the program rather than the program to them -- the write goes through and
    // this says the tables must be rebuilt before anything reads one.
    //
    // Marked rather than rebuilt on the spot: a rebuild in the middle of a parse
    // moves every table the caller is standing on. csp_cycle rebuilds at its
    // top, and csp_process_line rebuilds at the end of the line -- which is what
    // covers a PAUSED session, where no cycle ever comes.
    uint8_t mid_stale;
    csp_instr_t  imm_scratch;            // dummy slot for immediate `> expr` eval fold
    // Segment map: str_seg[k] is the DECL INDEX of segment k's header slot, and
    // its payload holds RAM string bytes [k*128 .. k*128+127]. 0 = not taken
    // yet (index 0 is always State, never a segment). Rebuilt by
    // csp_str_recount, which is what /clear, /undo, a ROM load and an EEPROM
    // load already call.
    index_t     str_seg[CSP_STR_MAX_SEGS];
    uint8_t     nseg;                    // segments taken
#if CSP_ERR_STR_BYTES > 0
    char        err_str[CSP_ERR_STR_BYTES]; // error-message %s arguments
#endif
#if CSP_DEFINE_BYTES > 0
    // #define names and values -- see the note at CSP_DEFINE_BYTES. Deliberately
    // NOT part of ram_str: it is the buffer a define is meant to relieve.
    char        def_str[CSP_DEFINE_BYTES];
    uint16_t    def_used;                // bump cursor into def_str
#endif

    csp_line_t  line;                    // line data

    // /undo. Where the four bump cursors stood before each of the last few
    // typed lines, so a line can be taken back by TRUNCATING to where it began
    // -- which is what /clear already does, only to the ROM baseline instead.
    //
    // strp is in here and that is the point: the string table is a bump
    // allocator too, so rolling it back returns the names a withdrawn
    // declaration introduced. Without it an undo would leak them until /clear
    // and the feature would need a compaction pass to be worth having.
    //
    // Only lines that APPEND leave a snapshot. #disable, a #param override and
    // a plain assignment all edit in place and move no cursor, so nothing is
    // pushed and /undo says there is nothing to take back rather than silently
    // withdrawing an older line the user had stopped thinking about.
#if CSP_UNDO_DEPTH > 0
    csp_undo_t undo[CSP_UNDO_DEPTH];
    uint8_t  undo_n;         // valid entries, 0..CSP_UNDO_DEPTH
    uint8_t  undo_head;      // next slot to write (ring)
    uint8_t  undo_group;     // /undo begin..end open: its lines are one mark
#endif

    // All leaf values live in the buffer heap (see doc/DESCRIPTORS.md). Each of
    // these is its own allocation, sized to csp_estimate in csp_rt_start.
    index_t    view_cap;          // leaves view[]/dset hold (csp_estimate.nleaf);
				  // rt_start reruns on any decl add so it stays >= max st_index
    // ROUTES: pairs of buffer ids, one per #route, built at rt_start. A pair
    // rather than a field on the buffer -- routes are few and buffers are many,
    // so four bytes per ROUTE beats four per buffer.
    index_t    buf_cap;          // buffers the table can hold (csp_estimate.nbuf)
    uint16_t   hp;                // heap bump cursor, bytes. Held rather than
				  // derived from buf[nbuf-1]: most leaves take
				  // heap without taking a buffer now, so the
				  // buffer table is no longer a record of what
				  // the heap has handed out.
    // The transaction model is permanent: rules read the committed DIN heap and
    // write the DOUT shadow; csp_commit copies dirty leaves DOUT->DIN. So a cycle
    // never sees its own writes -> sequential and reactive yield the same state.
    // ONE allocation holds both halves: heap[DOUT] points at its second half, so
    // only heap[DIN] is owned (freed). heap_cap is the usable bytes per half.
    uint16_t   heap_cap;          // heap bytes per half (csp_estimate.heap)
    // DLOCAL: a #local is a formula, valid for one cycle and outside the
    // transaction, so it has one copy and not two. Its region follows the two
    // halves in the same block: [DIN][DOUT][DLOCAL].
    //
    // Run sequentially, an instance runs from its OP_NEW to its LEAVE without a
    // break, and its #locals mean nothing outside that stretch. So the locals
    // of EVERY instance of EVERY module can share one frame at the start of
    // DLOCAL, as large as the largest module needs -- a C function's locals
    // are one stack frame whatever the caller. What cannot share keeps a slot
    // of its own after the frame: Main's locals (Main runs around the NEWs),
    // a `#local out` (read from outside), a `#local in` (holds its default),
    // a local something watches for change
    // (lwatch), the locals of a module with an instance inside it, and all of
    // them when the program runs reactively (the queue interleaves instances).
    uint8_t*   lheap;             // the DLOCAL region (heap[DIN] + 2 * half)
    uint16_t   lhp;               // its bump cursor, from the end of the frame
    uint16_t   lheap_cap;         // its bytes (csp_estimate.lheap)
    uint16_t   lfp;               // frame cursor of the instance being set up;
				  // 0xffff: this one does not use the frame
    uint16_t   lframe;            // the frame's bytes: lheap[0, lframe) is shared
    set_group_t* lwatch;          // decls watched for change (local_watch_scan)
    // Leaves whose TRUTH changed at the last commit (view_cap bits): what
    // rising()/falling() on a #variable read. Its old and its new value meet
    // only in the commit, so that is where the edge is taken.
    set_group_t* eset;
    // Leaves whose VALUE changed at the last commit (view_cap bits): what
    // changed() on a #variable reads. Taken there for the same reason, and so
    // the rule order does not matter: a rule reading changed(V) before the
    // one writing V sees it in the next cycle, with V already new.
    set_group_t* cset;
    // allow device output latch=0 or disallow latch=1
    uint8_t latch;
    // Firmware upgrade mode: while this is set, csp_process_line hands every
    // line to the hex receiver instead of the parser. Execution is stopped for
    // the duration -- a rule firing mid-write would change timing the flash
    // controller is not expecting, and there is nothing for the program to do
    // while its own storage is being rewritten.
    uint8_t up_active;
    // /patch receiving: every line is hex for it (csp_patch_line), and
    // execution waits until the last one has come.
    uint8_t pt_active;
    // check if any node has been set: anyx|anyd == CSP_TRUE
    int8_t  anyd;  // CSP_TRUE|CSP_FALSE
    
    // Object number -> where that object's members start in the decl index
    // space. Indexed by a REAL object number (1..nq), never by the selector in
    // an encoded index -- those two used to be the same number space and are not
    // any more. Slot 0 is the global base and is always 0.
    //
    // Sized to the objects the program HAS (csp_estimate.nobj) and laid out with
    // the other derived tables in csp_rt_start, not reserved at a MAX_OBJECTS
    // worst case. object[] is the reverse map, decl index of object m; both are
    // rebuild-time caches -- the durable record of which object a declaration is
    // lives in the declaration itself (mq.m). See csp_object_decl.
    index_t* offs;                 // offset to object locals, obj_cap slots
    index_t* object;               // decl index per object, obj_cap slots
    index_t  obj_cap;              // slots allocated (== nobj + 1, for the 1-base)
    // The base a CURRENT-relative index resolves against: offs[cur], kept in step
    // by OP_NEW/OP_LEAVE, by the reactive dispatcher, and one-shot by OP_SETO.
    // Its own field rather than offs[CURRENT], which is what it was while CURRENT
    // was a spare slot in an object-numbered array.
    // stack used during eval
    int esp;                       // eval stack pointer
    struct PACKED { index_t ix; uint8_t cur; }
	stack[MAX_STACK_DEPTH];
    unsigned reactive:1;         // 1 if push backedges to queue
    unsigned sweep:1;            // 1 during a full sequential sweep (csp_eval /
				 // reactive seed): OP_NEW/LEAVE enter/leave objects.
				 // 0 during csp_react single-rule dispatch.
    unsigned seed_all:1;         // 1 during the first cycle: OP_CHG reads true for
				 // every input so each <- binding fires once to
				 // establish its initial value (least surprise).
    unsigned paused:1;           // 1 = /pause: driver runs no cycle (inspect/edit)
    // /step N: cycles still owed while paused. The driver runs one and counts
    // down, so paused stays set and the run stops again by itself.
    //
    // This is what makes a set of values ONE cycle. A `> X = 1' typed at the
    // prompt runs a cycle of its own, which is right for a person poking at a
    // thing -- but a tool that has three inputs belonging to the same instant
    // would get three cycles, and a trace played back that way does not match
    // the model it came from. /pause, set, /step is the sequence that behaves
    // like real hardware: every DIN committed at the top of one cycle.
    uint16_t step_left;
    unsigned live:1;             // 1 = /live: rules frozen but I/O runs, so you can
				 // poke outputs (> Led=1 drives the pin) and watch
				 // inputs while the program logic stands still
    unsigned edited:1;           // 1 = program changed while paused; /resume rebuilds
    unsigned dis_stale:1;        // 1 = #disable/#enable since dis_ip was marked: the
				 // next cycle re-marks it in place, no rebuild
    unsigned started:1;          // 1 once csp_rt_start has allocated+set up leaves;
				 // 0 with -b before /resume (value ops not ready)

    // Firmware ROM executes in place from flash (see doc/ROM_RAM.md); RAM holds
    // patches. The logical index space is [0,rom_n*) = ROM (read via the pointers
    // below), [rom_n*, .) = RAM (ram_*[logical - rom_n*]). rom_n*==0 => no ROM
    // active, everything is RAM. Also the ROM/RAM boundary /list tags against.
    // ONE descriptor, not six fields. These are the section pointers of a single
    // image and img_p_t already names exactly that, so the loader commits them
    // with one struct assignment instead of six stores -- and it stays one
    // assignment if a section is ever added. csp_enq_elist used to read the
    // rom_idg/rom_ofs/rom_edg globals directly, which tied the runtime to ONE
    // image; only the loader names an image now, everything downstream goes
    // through here. All NULL (rt_init's memset) when no ROM is active, and .idg
    // /.ofs/.edg are NULL when rom_nedg == 0.
    img_p_t rom_p;
    // Unpacked-decl cache. A ROM decl lives in PROGMEM on AVR, where a
    // bit-field cannot be read through a pointer at all -- the record has to be
    // copied to RAM before `.type` means anything. csp_decl_ref does that copy
    // ONCE per index and hands back a pointer to the copy, so the ~140
    // decl(st,i,fld) sites become a call plus one `ldd Z+q` (q is 0..7, inside
    // AVR's displacement) instead of an 8-byte struct return that every caller
    // spills to its own frame. A RAM decl needs no copy and is returned where
    // it lies.
    //
    // Keyed by index+1 so a zeroed struct is a cold cache. ROM is immutable, so
    // the only invalidation is a new image binding rom_p/rom_nd.
    //
    // A returned pointer dies when its slot is reused, which with one slot is
    // the very next ROM reference. decl() is a statement expression for exactly
    // that reason -- it loads the field before the enclosing expression goes
    // on, so `f(decl(st,a,x), decl(st,b,y))` is safe whichever argument gcc
    // evaluates first. Code that calls csp_decl_ref directly must load before
    // it calls again. The cache is compiled in on EVERY target, not just AVR,
    // so host tests run the same eviction.
    csp_decl_t dcache[CSP_DCACHE_N];
    index_t    dcache_key[CSP_DCACHE_N];  // index + 1; 0 = empty slot
    uint8_t    dcache_next;               // round-robin victim (N > 1 only)
    index_t rom_strp;            // # ROM string bytes (RAM string base)
    // Walk cache for csp_str_ofs. A handle is the Nth string, so resolving one
    // means counting length bytes from the start -- and the readers that do it
    // most (a listing, a name lookup over every decl) go through the handles in
    // ascending order, so remembering the last one turns the whole sweep from
    // O(n^2) into O(n). Purely derived: csp_str_recount resets it, and nothing
    // depends on it being warm.
    sindex_t str_cid;            // last handle resolved (0 = cold)
    sindex_t str_cofs;           // and its byte offset
    index_t rom_ns;              // # baseline states (INIT/NORMAL + ROM states);
				 // EEPROM persists only the runtime additions above
    index_t rom_nedg;            // # ROM reactive-graph edges (0 = no baked graph)
    // Where the RUNTIME ends and a program begins. csp_rt_init creates the
    // implicit State variable and its name before any program exists; with no
    // firmware image linked those sit at index 0, exactly where rom_* says a
    // program starts. Anything that resets "back to the ROM baseline" must floor
    // at these instead, or it deletes State -- and then the State gate in
    // csp_eval reads a slot that is not State's and every ungated rule quiesces.
    // Persistence must use the SAME floor on the save and the load side, or the
    // counts disagree and a restore lands one decl out.
    index_t sys_nd;
    index_t sys_nn;
    index_t sys_strp;
    // The built-in Sys namespace (csp_sys_module): its module declaration and
    // its one instance. Held so the listing can leave them out -- /list is meant
    // to paste back as source, and a built-in cannot be re-declared -- and so
    // platform code has them without a name lookup. BAD_INDEX when the build
    // has no Sys (CSP_NO_SYS_MODULE) or a loaded image predates it.
    index_t sys_mod;
    index_t sys_obj;
    // Registry index of the image csp_load_rom actually booted, or -1 for the
    // linked rom_image (which is not in the registry). Published as sys.Image
    // once csp_rt_start has slots to publish into -- the NUMBER /images prints,
    // so "which one am I running" has one answer in both places.
    int8_t  image_no;
    // crc_hdr of the image csp_load_rom actually BOOTED -- the eeprom patch's
    // fingerprint. Not read from rom_image: with more than one image linked the
    // registry picks the highest generation, which is a DIFFERENT program, and
    // fingerprinting the one that was not booted accepts a patch built against
    // something else. Its declaration indices and name handles then address the
    // wrong table -- observed as a saved `Z` coming back as a second `R`.
    uint16_t rom_fp;
    // Which image to boot NEXT time, as sys.Boot holds it -- read out of the
    // settings store before csp_load_rom runs, because the choice has to be
    // made before an image is loaded. CSP_BOOT_AUTO means "no preference".
    uint8_t boot_want;
    // How much of the RAM patch eeprom currently holds a copy of, counted from
    // CSP_BASE_ND/CSP_BASE_NN. Set by a successful save (everything in RAM is now
    // in eeprom) and by a successful load (what came back), zeroed by /clear and
    // by an eeprom erase. /list turns it into the E tag: a RAM line inside the
    // watermark is recoverable, one past it is lost for good when RAM is dropped.
    // It counts, it does not compare -- a #disable after a save leaves the tag in
    // place, because the DECLARATION is still the one eeprom holds.
    index_t ee_nd;
    index_t ee_nn;

    // The SETTINGS store: values for things the firmware already declares -- a
    // #param trimmed against this motor, a pin moved because this board is wired
    // differently. Held in RAM in the same wire format eeprom keeps, so /save is
    // a block write and a load is a block read.
    //
    // A separate store from the patch above because it has a separate LIFETIME.
    // The patch is program text belonging to one firmware and is dropped when
    // rom_fp moves; a setting belongs to the UNIT and must survive a reflash.
    // That is also why an entry names its target as CHARACTERS: a reflash
    // renumbers every declaration, so an index would point somewhere else.
    // See doc/EEPROM.md.
    uint8_t  settings[CSP_SETTINGS_BYTES];
    uint8_t  set_dirty;          // changed since the last save (/settings tag)


    // Everything the TOKENIZER and PARSER need and nothing else does. Grouped so
    // the compiler half has a named surface instead of a dozen loose fields
    // sharing a struct with the runtime -- and so it is obvious when a runtime
    // path reaches into parse state, which is a bug waiting to happen (see gsx:
    // `sx` moves while a module is being typed, so anything running on a CYCLE
    // must not read it).
    //
    // It stays INSIDE csp_rt_t rather than being passed on its own: the parser
    // emits into the same arena the runtime executes from -- decls, strings and
    // instructions are all reached through st -- so a pointer to just this would
    // not be enough to parse with. What it buys is a boundary you can see.
    // The COMPILER's state, or NULL on a node that cannot compile.
    //
    // A pointer and not a member: none of this is the runtime's. It is the
    // module being defined, the register allocator, the parse-rollback mark,
    // the scratch list a `<-` binding collects its variables in -- all of it
    // meaningless once nothing can be typed. An exec-only node carried 108
    // bytes of it on an AVR and, worse, a runtime struct that named a compiler
    // type as if it owned one.
    //
    // NULL is the tier, checkable at runtime: the three places csp_rt.c still
    // asks about it now read "if there is a compiler, and it is mid-module",
    // which is what they always meant.

    int list_state;              // during listing: state of the #in block being
                                 // rendered (-1 = none), suppresses State==S in cond
    int list_implicit;           // during listing: this rule is a bare NORMAL+
                                 // rule -- suppress its State==INIT||State==NORMAL
    uint8_t list_states[MAX_IN_STATES]; // during /list: states of the #in block
    uint8_t list_nstate;         // being rendered -- suppress State==<any of them>

    // calculated by csp_rt_start
    index_t nt;                  // number of timers
    index_t nm;                  // number of modules
    // io/timer are sized to the actual program (csp_estimate) and allocated in
    // csp_rt_start -- not MAX_* reserved -- so a program may have as many as it
    // declares (bounded only by RAM). *_cap is the allocated length.
    //
    // ONE list, not an input list and an output list. Direction is a runtime
    // property (a rule may write .dir), so a pin cannot be filed under the
    // direction it was declared with -- it would be missing from the other list
    // the moment it turned round. Both phases walk this list and gate on the
    // slot's CURRENT dir. It is also smaller than the two it replaces: an inout
    // entry used to be stored twice.
    // These lists are walked OUTSIDE any object -- csp_input, csp_output, the CAN
    // mark pass, the board's pin sync -- so each entry has to say which instance
    // it belongs to. The index itself cannot: it carries a one-bit selector, not
    // an object number. Hence the parallel *_obj byte per entry, and csp_io_at /
    // csp_timer_at, which bind the context before handing the index back.
    index_t* io;                 // digital/analog/field entries, io_cap slots
    uint8_t* io_obj;             // owning object per io[] entry (0 = global)
    index_t  io_cap;
    index_t* timer;              // list of timers, timer_cap slots
    uint8_t* timer_obj;          // owning object per timer[] entry (0 = global)
    index_t  timer_cap;
    // Interrupts. NOT a list: a source is an io[] entry whose
    // declaration carries an irq, and io[] is already walked every cycle -- so
    // the sources are numbered by their ORDER in that walk and csp_setup_events
    // and csp_input_event agree by both walking it the same way. One list less
    // to size, allocate and keep in step.
    //
    // irq_hw is which of those numbers the board armed IN HARDWARE.
    //
    // irq_sw is the rest of the digital ones: a source the silicon cannot arm
    // is detected in SOFTWARE instead, by comparing the pin's level between
    // cycles -- so `#digital P in falling 2:1` works on every board and a
    // program does not have to know which kind it got. The difference is real
    // and /state shows it: `~` samples, and a pulse shorter than a cycle is
    // lost where hardware would have caught it.
    //
    // A source in NEITHER (an analog `ready` nobody implements) keeps its slot
    // so the numbering does not shift, and never fires.
    uint32_t irq_hw;
    uint32_t irq_sw;
    uint32_t irq_lvl;            // last level seen, per software slot
    uint8_t  ne;                 // interrupt sources, <= CSP_MAX_EVENTS
    index_t* module;             // list of modules, mod_cap slots
    index_t  mod_cap;
    // Rule bodies counted at EMIT time (alloc_instr_ptr), no scan. csp_rebuild
    // snapshots the counter into graph_rules, so n_rule_emit != graph_rules
    // means "code was added since the last rebuild" -- the cheap staleness test
    // csp_cycle uses. Unconditional: emission happens with or without reactive.
    index_t  n_rule_emit;
    index_t  graph_rules;        // n_rule_emit the last rebuild covered
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
    // Rule bodies are numbered densely 0..n_rule-1 in instruction order (csp_csr),
    // and it is that ORDINAL -- not the raw instruction index -- that edg[] stores
    // and the queue carries. Raw ip spans MAX_INSTRS, of which only rule bodies can
    // ever be queued, so an (obj,ip) key space is almost entirely holes; (obj,ord)
    // is dense. rule_ip maps back on dequeue. The numbering composes with a baked
    // ROM graph for free: dumping ran the same walk with rom_nn == 0, so rescanning
    // [0,rom_nn) reproduces exactly the ordinals rom_edg was baked with.
    // Pending work is a BIT SET over (ord,obj) keys, not a queue. The set already
    // is the pending state -- a queue would only add an order, and the order it
    // adds is the wrong one: fed in change order it runs rules in whatever
    // sequence their triggers fired, so an overriding rule loses whenever its
    // trigger changed first (see tests/unit/rule_order.csp). Walking the set
    // upwards evaluates in ORDINAL order = instruction order = the order the
    // rules are written, which is what "last rule wins" means.
    //
    // Two sets: work for THIS cycle, and what this cycle queues for the NEXT.
    // csp_react swaps them, so a rule enqueued while its own cycle runs waits its
    // turn -- the same generation split the old cycle_end snapshot gave.
    // Dedup is inherent (a bit is set or it is not) and a bit set CANNOT overflow,
    // so the silent drop a full queue used to cause is gone by construction.
    // back references
    // Reactive graph, sized to the actual node/edge counts in csp_csr (own
    // allocation, not the arena). graph_n = nodes it was built for; a decl added
    // after the last csr is >= graph_n and simply has no edges (enq skips it).
#endif
    // #disable / #enable. Two representations, on purpose:
    //
    // dis_rule is keyed by the user-facing rule NUMBER and is the source of
    // truth. It has to survive csp_rebuild (which resets the middle allocator)
    // and it is what a range like "3 7-9" writes, so it lives on the struct.
    //
    // dis_ip is keyed by the rule's FIRST INSTRUCTION -- where its condition
    // starts, which is what csp_eval_rule is entered with and what rule_ip
    // holds -- so the sequential and reactive paths agree without either
    // knowing about the other. Derived in csp_rebuild, and only allocated when
    // something is actually disabled: NULL is the common case and costs one
    // test in the hot loop.
    bitset_decl(dis_rule, MAX_DIS_RULES);
    set_group_t* dis_ip;       // ps.nn bits, or NULL when nothing is disabled
#if defined(CSP_HAVE_FIRED)
    // The OP_RULE ips whose guard held this cycle, PER OBJECT: bit
    // cur * ps.nn + ip, so a module's rules -- one copy of code, run once per
    // instance -- say which instance fired them. Only while fired_on
    // (--fired): allocated by csp_rebuild, cleared by csp_cycle.
    set_group_t* fired_ip;
    index_t  fired_nq;           // objects the table was sized for
    uint8_t  fired_on;
#endif
    index_t  n_rule_no;        // rules seen by the last numbering walk
    uint32_t cycle;
    // Refresh rate, measured not estimated: cycles completed per second over the
    // last full second. In sequential mode this is the number that matters --
    // every rule runs every cycle, so it says directly how much headroom a
    // program has left. Costs one compare per cycle and ten bytes.
    uint32_t hz_t0;            // ms at the start of the window
    uint32_t hz_c0;            // cycle count at the start of the window
    uint16_t hz;               // cycles/s over the last completed window
#if defined(USE_STATISTICS) && (USE_STATISTICS==1)
    uint32_t num_eval_rule;    
    uint32_t num_eval0;
#endif
    // user-defined functions (checked before builtin)
    const csp_func_t* ufuncs;
    uint8_t num_ufuncs;
    uint8_t ufuncs_rom;          // 1 if the ufuncs table is in ROM (PROGMEM)
    // user hook to lookup platform constants
    csp_const_fn uconst;
} csp_rt_t;

// The hot block must stay inside AVR's `ldd Rd, Z+q` displacement (q <= 63).
// `nio` is its last member and the block ends at byte 63 exactly, so there is
// no slack: adding a member, or growing one, pushes something out and quietly
// costs the six bytes per access it was moved here to save. The fix is never
// to raise the bound -- it is to take something back out.
//
// AVR-only because 64 is an AVR number: host pointers are four times as wide
// and the same members do not fit. That does NOT make this a target-only
// check. utils/width_check.sh compiles this tree with avr-gcc and runs inside
// `make test`, so the assert fires on a workstation, not on a board.
#if defined(__AVR__)
CSP_STATIC_ASSERT(offsetof(csp_rt_t, nio) + sizeof(((csp_rt_t*)0)->nio) <= 64,
		  "csp_rt_t hot block no longer fits AVR's ldd displacement");
#endif

// The floor every "reset back to the baseline" must respect: the ROM image if
// one is linked, otherwise what csp_rt_init created. Save and load MUST use the
// same one, or the patch counts disagree and a restore lands a decl out.
#define CSP_BASE_ND(st)   (((st)->rom_nd   > (st)->sys_nd)   ? (st)->rom_nd   : (st)->sys_nd)
#define CSP_BASE_NN(st)   (((st)->rom_nn   > (st)->sys_nn)   ? (st)->rom_nn   : (st)->sys_nn)
#define CSP_BASE_STRP(st) (((st)->rom_strp > (st)->sys_strp) ? (st)->rom_strp : (st)->sys_strp)
// ram_str[] and ram_instr[] are indexed RELATIVE to the ROM sizes -- ram_str[0]
// is logical position rom_strp. So a logical floor has to be turned back into a
// buffer offset before it can slice those arrays. Zero whenever the floor is
// the ROM baseline, non-zero only when the runtime's own decls sit below it.
#define CSP_RAM_STR_OFF(st) (CSP_BASE_STRP(st) - (st)->rom_strp)
#define CSP_RAM_NN_OFF(st)  (CSP_BASE_NN(st)   - (st)->rom_nn)

// Read a whole RO record by value. On AVR the ROM segment is in PROGMEM, so we
// copy it into a RAM temporary -- then bit-field access works as usual. (The
// "clever" bit: never deref a PROGMEM struct directly.)
#if defined(__AVR__)

static inline void ro_copy_decl(const csp_decl_t* p, csp_decl_t* dst)
{
    memcpy_P(dst, p, sizeof(csp_decl_t));
}

static inline void ro_copy_instr(const csp_instr_t* p, csp_instr_t* dst)
{
    memcpy_P(dst, p, sizeof(*dst));
}

// NOT static inline, unlike its neighbours: the image header is 60 bytes, so
// gcc never actually inlines the copy -- it emits an out-of-line body in EVERY
// translation unit that mentions it, and the linker cannot merge them because
// each is TU-private. That showed up in the map as ro_header.lto_priv.109 AND
// .110, 82 bytes each. One definition, in csp_rt.c (same reasoning as
// csp_get_decl below). The small records above really do inline and stay here.
extern csp_image_header_t ro_header(const csp_image_header_t* p);
// The descriptor lives in PROGMEM like everything else it names -- eight
// pointers is 16 bytes of RAM per image on AVR, and images are meant to come in
// threes (a program, a FAILSAFE, a spare). Copied out once per load.
extern csp_image_ref_t ro_ref(const csp_image_ref_t* p);   // ditto: 16 bytes
static inline csp_sect_t ro_sect(const csp_sect_t* p)
{ csp_sect_t v; memcpy_P(&v, p, sizeof(v)); return v; }

#elif defined(CSP_RO_POISON)
#define ro_copy_decl(p,d) (*(d)) = ro_decl(p)
#define ro_copy_instr(p,d) memcpy((d), csp_ro_real(p), sizeof(csp_instr_t))
#define ro_header(p) (*(const csp_image_header_t*)csp_ro_real(p))
#define ro_ref(p)    (*(const csp_image_ref_t*)csp_ro_real(p))
#define ro_sect(p)   (*(const csp_sect_t*)csp_ro_real(p))
#else
#define ro_copy_decl(p,d) memcpy((d), (p), sizeof(csp_decl_t))
#define ro_copy_instr(p,d) memcpy((d), (p), sizeof(csp_instr_t))
#define ro_header(p) (*(p))
#define ro_ref(p)  (*(p))
#define ro_sect(p) (*(p))
#endif

// Segment-aware read by logical index: a firmware ROM index reads flash (via the
// PROGMEM-safe ro_decl/ro_instr), a RAM index reads ram_*[logical - base]. ROM
// is never written -- writes go to the RAM slots (ram_decl_at/ram_instr_at),
// whose logical index is always >= the base. With no ROM active (rom_n*==0) all
// of these reduce to plain ram_* access. NOINLINE (defined in csp_rt.c) so the
// flash-copy is not expanded at every decl()/instr() site (code size on AVR).
extern void csp_load_decl(csp_rt_t* st, index_t i, csp_decl_t* dst);
extern value_t decl_init(const csp_decl_t* d, value_t v);  // a float's: IEEE bits
// Same read, but by POINTER into RAM: a RAM decl in place, a ROM decl unpacked
// into st->dcache. The pointer is valid until CSP_DCACHE_N further DISTINCT ROM
// decls are referenced -- fine for reading a field out of an expression, never
// store it. This is what decl(st,i,fld) is built on.
extern const csp_decl_t* csp_decl_ref(csp_rt_t* st, index_t i);
extern void csp_load_instr(csp_rt_t* st, index_t n, csp_instr_t* dst);

// one string byte at a raw BYTE OFFSET into the table (length byte or char).
// For a string, use csp_str_len / csp_str_at, which take a HANDLE; this one is
// for walking the table itself.
// RAM write slots -- logical index must be at/above the ROM base. decl grows
// DOWN from the pool top, so the local index is negated (ram_decl points at
// local 0, the topmost slot; local 1 is ram_decl[-1], and so on). Declared here
// because the string accessors below resolve segments through it.
#define ram_decl_at(st, logical)  (&(st)->ram_decl[(st)->rom_nd - (logical)])

#define ram_instr_at(st, logical) (&(st)->ram_instr[(logical) - (st)->rom_nn])

// Address of payload slot `k` (1..num) of the segment whose header is at `h`.
//
// Instructions grow UP in RAM and a ROM image is an ascending array, so the two
// run the same way -- unlike declarations, which grow down and would have made
// the same logical slot sit at opposite ends. Nothing has to be written in
// reverse, and one offset works for either.
// Next instruction index after `i`, stepping over a string segment's payload.
//
// EXECUTION does not need this -- OP_SEGMENT is a jump, so eval steps past the
// run on its own. It is the loops that walk the stream LINEARLY that do: the
// reactive graph builder, the rule scanners, the ROM emitter. Payload is
// identifier text, so its opcode nibble is a character, and one in four reads
// as something with operands to chase.
// instr_next is a WORD now (utils/words.terms), on the iop phrase. It was
// `static inline` and expanded at six walk sites; one function is smaller in
// both back ends, and in the bytecode one it is a call.
#define instr_next(st, i) csp_instr_next((st), (i))

static inline char* csp_seg_slot(csp_rt_t* st, index_t h, unsigned k)
{
    index_t i = h + k;
    if (i < st->rom_nn)
	return (char*)&st->rom_p.instr[i];
    return (char*)ram_instr_at(st, i);
}

// Byte pointer for a RAM-local offset, resolved through the segment map.
//
// ADDRESSES RUN BACKWARDS in the decl pool: ram_decl_at(i) is
// &ram_decl[rom_nd - i], so a HIGHER index is a LOWER address. The payload is
// therefore contiguous and ascending from the LAST slot of the run, which is
// why the base is taken at header + CSP_STR_SEG_SLOTS.
static inline char* csp_ram_str_at(csp_rt_t* st, sindex_t r)
{
    index_t h = st->str_seg[r >> CSP_STR_SEG_BITS];
    return csp_seg_slot(st, h, 1) + (r & CSP_STR_SEG_MASK);
}

// THE one place identifier text is read, and therefore the one place that has
// to know which address space it is in.
//
// Identifier text lives in DECL_SEGMENT runs, and a run is reached the same way
// whether its slots came from flash or from the pool -- but READING it is not
// the same. csp_seg_slot hands back &rom_p.instr[i] for a run that arrived with
// the IMAGE, and on AVR that is a FLASH address. Dereferenced with a plain `*`
// it reads the DATA space at the same number, which is not the text and on a
// part with more RAM than 64 K of flash is not anything.
//
// What that looked like, on a mega (2026-09-09): every length byte read as 0,
// so csp_str_recount's walk -- `ofs += csp_str_byte(ofs) + 1` -- stepped one
// byte per string and counted 61 names in 61 bytes of text. `/memory` said
// `string 61` and `names 61`, the same number twice, where the host said 61 and
// 11. Setup then failed with "out of memory" laying out tables sized from a
// name count five times too big.
//
// csp_get_instr has always done this correctly (ro_instr for the ROM range);
// this is the same split, one level down. Every segment-aware helper above --
// csp_str_len, csp_str_char, csp_str_ofs, and csp_str_ncmp/eq/eq_ro in
// csp_rt.c -- is built on this one read, which is why fixing it here fixes all
// of them.
//
// A run's payload slots are contiguous, so the whole record is on one side of
// rom_nn and the header's own slot decides for all of it.
static inline uint8_t csp_str_byte(csp_rt_t* st, sindex_t pos)
{
    index_t     h = st->str_seg[pos >> CSP_STR_SEG_BITS];
    const char* p = csp_seg_slot(st, h, 1) + (pos & CSP_STR_SEG_MASK);

    if ((index_t)(h + 1) < st->rom_nn)
	return ro_byte((const uint8_t*)p);
    return (uint8_t)*p;
}

// Step from the end of one segment's text to the start of the next.
//
// A record may not straddle a boundary, so a segment's tail goes unused when the
// next name will not fit -- and a ROM segment's tail is unused from the moment
// it is loaded, because RAM names cannot be written into flash. Both are the
// same thing: the header's `used` says how far the text goes, and past that the
// walk jumps to the next segment.
//
// This is what a fill BYTE cannot do. Marking the tail works while the tail is
// writable; a loaded image's is not.
static inline sindex_t csp_str_skip_fill(csp_rt_t* st, sindex_t ofs)
{
    while (ofs < (sindex_t)st->ps.strp) {
	index_t h = st->str_seg[ofs >> CSP_STR_SEG_BITS];
	csp_instr_t ci;
	unsigned used;
	if (h == BAD_INDEX)
	    break;
	csp_load_instr(st, h, &ci);
	used = csp_instr_get_sg_used(&ci);
	if ((ofs & CSP_STR_SEG_MASK) < used)
	    break;
	ofs = (ofs + CSP_STR_SEG_BYTES) & ~(sindex_t)CSP_STR_SEG_MASK;
    }
    return ofs;
}


// A string HANDLE -- what a decl's `name` and a V_STRING value hold -- resolved
// to the byte offset of its LENGTH BYTE. Handle 0 means "no string" and has no
// offset, so every reader tests for it first.
//
// A handle is an ID: handle N names the Nth string in the table, counting from
// 1. That is what makes the 9-bit name field hold 512 NAMES rather than 512
// bytes -- at a mean name of four characters, six times the room.
//
// The cost is that resolving one means counting, and the cache above is what
// keeps that from mattering: every sweep that resolves many handles does it in
// ascending order. Nothing in EXECUTION resolves a handle at all -- names are
// for the parser and the listing.
static inline sindex_t csp_str_ofs(csp_rt_t* st, sindex_t h)
{
    sindex_t i, ofs;

    if (st->str_cid && (h >= st->str_cid)) {   // resume from the cache
	i = st->str_cid; ofs = st->str_cofs;
    }
    else {
	i = 1; ofs = 0;
    }
    while (i < h) {                            // one step per string
	ofs = csp_str_skip_fill(st, ofs);      // past a segment's unused tail
	ofs += csp_str_byte(st, ofs) + 1;      // length byte + that many chars
	i++;
    }
    ofs = csp_str_skip_fill(st, ofs);
    st->str_cid = h; st->str_cofs = ofs;
    return ofs;
}

// Length of the string a handle names. 0 for the null handle.
static inline uint8_t csp_str_len(csp_rt_t* st, sindex_t h)
{
    return h ? csp_str_byte(st, csp_str_ofs(st, h)) : 0;
}

// Character i of the string a handle names, read segment-aware (a ROM name is
// in flash, a RAM one is not, and the caller cannot tell which).
static inline uint8_t csp_str_char(csp_rt_t* st, sindex_t h, int i)
{
    return csp_str_byte(st, csp_str_ofs(st, h) + 1 + i);
}

// char* to the CHARACTERS a handle names (host: RODATA is normal memory; an AVR
// PROGMEM string needs a copy-out API -- deferred). Base 0 -> ram_str.
static inline char* csp_str_at(csp_rt_t* st, sindex_t h)
{
    sindex_t pos = csp_str_ofs(st, h) + 1;
    // Safe as a raw pointer because no record straddles a segment boundary --
    // new_string skips to the next one rather than split a string.
    return csp_ram_str_at(st, pos);
}

// RAM write slots -- logical index must be at/above the ROM base (RAM region).
// decl grows DOWN from the pool top, so the local index is negated (ram_decl
// points at local 0, the topmost slot; local 1 is ram_decl[-1], and so on).
#define ram_str_at(st, logical)   (*csp_ram_str_at((st), (logical)))

// Read one field of declaration `i`, whichever segment it lives in.
//
// The field is read by a GENERATED accessor (gen/csp_layout.h, from
// utils/layout.terms), not by naming a bit-field of csp_decl_t. That is why the
// field argument is spelled md_n and not md.n: the name is pasted, so every one
// of these sites goes through the one description the micro-csp field table is
// built from as well. Neither can drift from the other because there is only
// one of them.
//
// The statement expression is load-bearing, not decoration: it sequences the
// csp_decl_ref call with the field read so the one-slot cache above cannot be
// evicted between them. Taking &decl(...) does not compile, which is the point.
#define decl(st,i,fld) \
    (__extension__({ const csp_decl_t* d_ = csp_decl_ref((st),(i)); \
	             csp_decl_get_##fld(d_); }))
// Read one field of instruction `n`, whichever segment it lives in.
//
// Like decl(), the field goes through a GENERATED accessor (gen/csp_layout.h,
// from utils/layout.terms) rather than naming a bit-field of csp_instr_t --
// which is why the field is spelled m_x and not m.x. No cache here: an
// instruction is four bytes, so the copy onto the stack costs less than the
// slot and the eviction rule a cache would need.
#define instr(st,n,fld) \
    (__extension__({ csp_instr_t i_; csp_load_instr((st),(n),&i_); \
	             csp_instr_get_##fld(&i_); }))

// Parser stack entry - tracks both register and declaration index
typedef struct PACKED {
    value_t val;     // if constant then the actual value is loaded here
    // xindex_t, not index_t: while an expression is being compiled a reference
    // may still name an object (`safe.State`), which an encoded index cannot say.
    // asm_mem_part/asm_memi narrow it and emit the OP_SETO. Costs two bytes per
    // stack entry, on a stack MAX_PARSE_STACK_DEPTH deep.
    xindex_t ix;     // declaration index (valid for variables)
    reg_t reg;       // register number (valid if loaded)
    union {
	// uint8_t vtf;     // vt + flags(soon)
	struct {
	    unsigned vt:TYPE_BITS;
	    unsigned L:1;    // == 1 when reg is valid (loaded)
	    unsigned I:1;    // == 1 when val is immediate value
	    unsigned X:1;    // == 1 when ix is decl index
	    unsigned part:PART_BITS; // csp_part_t, PART_VAL for the plain value
	    // A[expr]: this entry is an ARRAY ELEMENT and areg holds its subscript.
	    //
	    // It rides on the ENTRY, not on a one-shot in cs, because the access is
	    // DEFERRED -- an entry is pushed at `]` and only becomes an LD/ST when
	    // csp_load or process_assign reaches it. `A[i] = B[j] + 1` has two
	    // subscripts live at once, which a single pending slot cannot hold.
	    //
	    // Free: vt(4)+L+I+X+part(4) is 11 bits of the union's 16, and these two
	    // are the remaining 5. The stack is MAX_PARSE_STACK_DEPTH deep, so a
	    // byte here would have been ten.
	    unsigned A:1;
	    unsigned areg:REG_BITS;
	};
    };
} rentry_t;


// Built-in function table (defined in csp_rt.c)
extern const csp_func_t csp_builtin_funcs[];

#ifdef CSP_FAULTS
// FAULTS, host only: between the world and the program. What the world
// writes to an input (a --sim's rule, a `>' from the panel) is X.true; the
// program reads X, X.true through the faults switched on. See csp_rt.c.
enum {
    FAULT_NONE = 0, FAULT_STUCK0, FAULT_STUCK1, FAULT_STUCK, FAULT_INVERT,
    FAULT_OFFSET, FAULT_FROZEN, FAULT_DELAY, FAULT_NOISE, FAULT_NMODES
};
extern int  csp_fault_dirty;          // X moved by a fault: dump the state
extern int  csp_fault_gen;            // counts every fault on or off
extern int  csp_fault_mode(const char* s, int len);
extern const char* csp_fault_name(int mode);
extern int  csp_fault_set(csp_rt_t* st, index_t ix, int mode, ivalue_t arg);
extern int  csp_fault_clear(csp_rt_t* st, index_t ix, int mode);
extern int  csp_fault_at(int i, index_t* ix, uint16_t* modes, ivalue_t* truev);
extern int  csp_fault_word(index_t ix, int mode, char* buf, int size);
extern void csp_fault_pre(csp_rt_t* st);
extern void csp_fault_post(csp_rt_t* st);
#endif
extern const uint8_t csp_num_builtin_funcs RODATA;  /* read with ro_byte */

extern csp_func_fn func_fn(const csp_func_t* fn, int i, int rom);
extern uint8_t func_arity(const csp_func_t* fn, int i, int rom);

// Resolve an encoded index to a flat decl index. OBJ(n) is a one-bit selector:
// 0 = global (base 0), 1 = CURRENT (base cbase). It is not an object number and
// does not index offs[].
static inline int st_index(csp_rt_t* st, index_t n)
{
    return (OBJ(n) ? st->cbase : 0) + INDEX(n);
}

// The same thing for a NAMED object, where the caller has the object number in
// hand. Used off the execution path -- setup, per-object init, listing -- which
// is where an object other than "global" or "the one running" gets addressed
// without an OP_SETO to say so.
#define st_index_obj(st, m, ix) csp_st_index_obj((st), (index_t)(m), (ix))

// Point the object context at `m`, the way OP_NEW does. For the passes that walk
// per-object data from OUTSIDE a rule: setup, the I/O and timer lists, the
// per-object State step, listing.
// csp_ctx_set, csp_io_at, csp_timer_at and st_index_obj are WORDS now
// (utils/words.terms) -- they reach st->offs[], st->io[] and st->timer[]
// through generated accessors that carry each table's own bound.
#define csp_ctx_set(st, m) ((void)csp_ctx_set_w((st), (index_t)(m)))

// Back to global. Every loop that used csp_ctx_set ends with this, so nothing
// downstream inherits a base belonging to whichever object happened to be last.
static inline void csp_ctx_reset(csp_rt_t* st)
{
    st->cur   = 0;
    st->cbase = 0;
}

// Entry i of the I/O / timer list, with its object bound. See the io/io_obj
// declaration for why the entry alone is not enough.
#define csp_io_at(st, i) csp_io_at_w((st), (index_t)(i))

#define csp_timer_at(st, i) csp_timer_at_w((st), (index_t)(i))

// Resolve a leaf index to its view descriptor (see doc/DESCRIPTORS.md).
// Step 2: table-driven. Every entry is still VIEW_SLOT with slot == st_index,
// so behaviour is identical to before. Step 3 starts emitting VIEW_HEAP.
static inline csp_view_t* csp_view(csp_rt_t* st, index_t n)
{
    return &st->view[st_index(st, n)];
}

#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
// Mark a rule for recalculation in an object's context. `ord` is a rule ORDINAL
// -- edg[] (and the baked rom_edg) already store ordinals, so there is no ip->ord
// lookup here; csp_react maps back via rule_ip when it runs the rule.
// Setting a bit twice is a no-op, so this needs no dedup test, and it cannot
// overflow: a key beyond the built set just means the graph has not been rebuilt
// for it yet (an object added since the last csr) and is dropped, as it was
// before -- such a rule has no edges to reach it anyway.
static inline void csp_enq(csp_rt_t* st, uint8_t obj, uint16_t ord)
{
    index_t e = MAKE_QENTRY(st, obj, ord);
    if (e < st->es.pending_cap)
	bitset_set(st->es.pending[st->es.gen], e);
}

// Is any rule waiting for the next cycle? The driver's idle test -- it used to
// ask whether the queue was non-empty.
static inline int csp_pending(csp_rt_t* st)
{
    uint32_t w, n = BITSET_GROUPS(st->es.pending_cap);
    for (w = 0; w < n; w++)
	if (st->es.pending[st->es.gen][w])
	    return 1;
    return 0;
}
#endif

extern value_t* csp_dio_slot(csp_rt_t* st, index_t ix, dio_t dir);
extern int csp_dio_slots(csp_rt_t* st,index_t ix,value_t** iptr,value_t** optr);
extern void csp_dio_set(csp_rt_t* st, index_t ix, value_t v, dio_t dir);
extern void csp_dio_get(csp_rt_t* st, index_t ix, value_t* vp, dio_t dir);

extern value_t  csp_value(csp_rt_t* st, index_t x);

static inline ivalue_t csp_ivalue(csp_rt_t* st, index_t ix)
{
    value_t v = csp_value(st, ix);
    return v.i;
}

static inline uvalue_t csp_uvalue(csp_rt_t* st, index_t ix)
{
    value_t v = csp_value(st, ix);
    return v.u;    
}

static inline fvalue_t csp_fvalue(csp_rt_t* st, index_t ix)
{
    value_t v = csp_value(st, ix);
    return v.f;        
}

static inline char* decl_name(csp_rt_t* st, index_t ix)
{
    // name is a LOGICAL string position: ROM range -> flash table, else RAM.
    // (On the host RODATA is ordinary memory; an AVR PROGMEM name needs a
    // copy-out API -- deferred.) At base 0 this is plain ram_str access.
    csp_decl_t d_;
    csp_load_decl(st, INDEX(ix), &d_);
    return csp_str_at(st, csp_decl_get_name(&d_));
}

// logical string position of a decl's name (for the segment-aware str helpers)
static inline sindex_t decl_name_pos(csp_rt_t* st, index_t ix)
{
    csp_decl_t d_;

    csp_load_decl(st, INDEX(ix), &d_);
    return csp_decl_get_name(&d_);
}

// Length of a decl's name, read segment-aware. decl_name() hands back a raw
// pointer that lands in FLASH for a ROM-range name and in RAM otherwise, and
// the caller cannot tell which -- so walking it with s[n] reads the wrong
// address space on AVR. These two go through csp_str_byte instead.
static inline int decl_name_len(csp_rt_t* st, index_t ix)
{
    return csp_str_len(st, decl_name_pos(st, ix));
}

static inline int decl_name_empty(csp_rt_t* st, index_t ix)
{
    sindex_t h = decl_name_pos(st, ix);
    return (h == 0) || (csp_str_len(st, h) == 0);
}

// Print a decl's name: `printf("%.*s", DNAME(st, ix))`. Two arguments, in the
// order a precision takes them.
//
// A string is NOT nul-terminated. The length byte in front of it is the only
// terminator there is -- which is what lets a name cost one byte of overhead
// instead of two, and on a 3.8-character mean name that was 17% of the table.
//
// The POINTER half goes through ro_maybe_ptr, because decl_name hands back a raw
// pointer that lands in the ROM IMAGE for a ROM-range name and in the arena
// otherwise -- and the caller cannot tell which. On AVR that is the difference
// between flash and RAM (see decl_name_len's note); under CSP_RO_POISON on the
// host it is the difference between the shadow and a page that is not there.
// Either way the caller is about to hand it to printf, which reads it as
// ordinary memory.
//
// This is what csp_str_at's note has called a "copy-out API -- deferred". It is
// not a copy: the translation is an address, and it is the identity outside the
// poisoned section. That is enough for printf and costs nothing in an ordinary
// build.
//
// HOST ONLY, and it always was: the two users are port/csp_dump.c and a DBG()
// in csp_compile.c, which expands to nothing off the host. A board lister prints
// a name with csp_print_str_at, which walks it a byte at a time and works in
// either address space.
#define DNAME(st, ix)  decl_name_len((st), (ix)), ro_maybe_ptr(decl_name((st), (ix)))

// `cs` is the compiler's state, or NULL for a node that only runs images.
extern int     csp_rt_init(csp_rt_t*,  int reactive, csp_cstate_t* cs);
// Load the #import the last parsed line asked for (cs->imp_*). The port's: it
// owns the file system. 0 loaded or already loaded, -1 with an error set,
// -2 when a line inside the imported file failed and has been reported.
extern int     csp_import_run(csp_rt_t* st);
extern int     csp_mem_init(csp_rt_t*, size_t size);
// Memory an already-parsed program needs, computed WITHOUT running csp_rt_start
// (mirrors its global+object walk, counting only). Lets /memory and -b show the
// sizing before allocation, and lets rt_start size its tables to the actual need.
typedef struct {
    index_t  nleaf;   // view[]/dset span = max leaf (st_index) + 1
    index_t  nbuf;    // buffers allocated
    uint16_t heap;    // heap bytes (per DIN/DOUT half). NOT uint32: csp_buf_t.hp
		      // is uint16_t, so a heap past 64K is unrepresentable
		      // anyway -- and on an 8-bit target every arithmetic op on
		      // this value cost twice what it needed to. An oversized
		      // program now fails in csp_buf_alloc (hp + nbytes >
		      // heap_cap -> ERR_TOO_MANY_DECLARATIONS), which is the
		      // same door it would have hit through hp.
    uint16_t lheap;   // DLOCAL bytes: the #locals, one copy, not doubled,
		      // the shared frame included
    uint16_t lframe;  // of which the frame the module instances share
    index_t  nio;     // device entries (digital/analog/field)
    index_t  nt;      // timers (global + per-object)
    index_t  nobj;    // objects (DECL_OBJECT), sizes offs[]/object[]
    index_t  nm;      // module definitions (DECL_MODULE), sizes module[]
} csp_estimate_t;
extern void    csp_estimate(csp_rt_t* st, csp_estimate_t* e);
// Backend hook: return >= `need` bytes of RAM for the code arena (called once at
// startup, never freed), or NULL on failure. Default is a static buffer (works
// on any target, no heap); a backend selects malloc with CSP_ARENA_MALLOC or
// provides its own definition with CSP_ARENA_CUSTOM (e.g. claim free RAM).
extern uint8_t* csp_arena_mem(size_t want, size_t* got);
// Load the firmware's default image (rom_image). Thin wrapper over
// csp_load_image, kept because every backend calls it by this name.
extern void    csp_load_rom(csp_rt_t*);
// Load a NAMED image. Verifies it (version, per-section CRC, header-free
// recovery via the end markers) and rebases the parse state onto it.
// 0 when the image is installed, -1 when it is refused. A refusal leaves st
// untouched, so the caller may try another image.
extern int     csp_load_image(csp_rt_t*, const uint8_t* base);
extern const csp_image_ref_t rom_image;
// How many images this firmware linked in, and the base of the i:th one.
extern int            csp_image_count(void);
extern const uint8_t* csp_image_at(int i);
extern int            csp_image_is(const uint8_t* base);
// The board restarted from software, for /reboot; the port's, where
// CSP_HAVE_REBOOT says there is one (csp_config.h).
extern void           csp_port_reboot(void);
extern const uint8_t* csp_find_image_no(unsigned role, int* nop);
// The same, ignoring registry indices whose bit is set in `skip` (0..31).
extern const uint8_t* csp_find_image_skip(unsigned role, int* nop,
					  uint32_t skip);
// The best linked image for a role: highest generation whose header verifies.
// NULL when the firmware carries none for that role.
extern const uint8_t* csp_find_image(unsigned role);
extern uint16_t csp_crc16(uint16_t crc, const void* data, size_t n, int is_rom);
extern int     csp_has_firmware(void);
// Declaration index of object number m, valid even before a rebuild has built
// the object[] cache (see the definition).
// csp_object_decl is a WORD (utils/words.terms); gen/csp_words.h declares it.
// Name position of state `snum`, 0 if there is none; and how many states are
// declared. Both derive from the DECL_STATES blocks -- there is no state table.
extern sindex_t state_name_pos(csp_rt_t*, int snum);
// csp_num_states is a WORD (utils/words.terms), declared in gen/csp_words.h.
// State number of the state named at string position `pos`, -1 if none.
// lookup_state_pos is a WORD (utils/words.terms); gen/csp_words.h declares it.
#define lookup_state_pos(st, pos) csp_lookup_state_pos((st), (index_t)(pos))
extern int     csp_rt_start(csp_rt_t*);
// Re-lay the whole program out (graph + leaf/device setup). Use this rather than
// calling csp_csr/csp_rt_start separately: they share one bump-allocated region.
extern int     csp_rebuild(csp_rt_t*);
// The runtime struct's size for the RAM model. Normally sizeof(csp_rt_t); the
// host sets it to a target's size (--board) so the simulation is not skewed by
// the host's 64-bit pointers. 0 = use the real sizeof.
extern size_t  csp_sim_state;
extern void    csp_set_ufuncs(csp_rt_t*, const csp_func_t*, uint8_t count, uint8_t rom);
extern void    csp_set_uconst(csp_rt_t*, csp_const_fn uconst);
extern const csp_func_t* csp_match_func(csp_rt_t*,
					const tstr_t* name,
					uint8_t arity, rentry_t* rarg,
					int* is_user, int* func_idx);
extern int     csp_set_reactive(csp_rt_t*, int onoff);
extern int     csp_set_latch(csp_rt_t*, int onoff);
extern int     csp_scan_line(csp_rt_t*,char* str,token_t* tv,size_t* num_toks);
extern int     csp_parse(csp_rt_t*, char* str);
// Build the reactive graph. 0, or -1 with ERR_OUT_OF_MEMORY when a table did
// not fit -- which the caller MUST propagate: a missing graph is a program that
// accepts rules, lists them, and never fires one.
// The code is about to grow by `add` bytes at one end. Notes whether that
// reaches the derived tables, which are then void until the next rebuild.
extern void    csp_mid_note_instr(csp_rt_t* st, size_t add);
extern void    csp_mid_note_decl(csp_rt_t* st, size_t add);
extern int     csp_csr(csp_rt_t* st);
// Segment-aware string helpers: operate on a logical string position (ROM in
// flash or RAM), so they are AVR-PROGMEM-safe where csp_str_at's raw pointer is
// not. NOINLINE to keep the flash-access logic in one place (code size).
extern int  csp_str_ncmp(csp_rt_t* st, sindex_t pos, const char* s, int n);
extern int  csp_str_eq(csp_rt_t* st, sindex_t pos, const char* s, int n);
// csp_str_eq against a RODATA string: both sides read a byte at a time through
// their own segment accessor, so neither has to be copied out first.
extern int  csp_str_eq_ro(csp_rt_t* st, sindex_t pos, rostring_t s, int n);
// How many rules the program has: the number #disable counts against, i.e. the
// OP_RULE count. Walks the stream, so it is always current -- st->n_rule_no is
// only as fresh as the last csp_rebuild.
extern index_t csp_n_rules(csp_rt_t* st);
#if defined(CSP_HAVE_FIRED)
// Where the rule whose OP_RULE sits at ip was written: its line, 0 when not
// known (a rule from a ROM image, or typed at the prompt), and the file.
// Recorded by the compiler from csp_src_file, which the host's file reader
// sets. Host only, beside the program rather than in it.
extern const char* csp_src_file;
extern int csp_rule_src(index_t ip, const char** file);
#endif
// An OP_RULE that is a rule, not a #local's formula or an instance's binding:
// what #disable and the listing number.
extern int csp_is_rule(csp_rt_t* st, index_t i);
extern int csp_rule_binds(csp_rt_t* st, index_t ri);
extern void csp_print_str_at(csp_rt_t* st, sindex_t pos);
extern index_t csp_eval(csp_rt_t* st);
extern index_t csp_eval_range(csp_rt_t* st, index_t start, index_t stop);
extern int     csp_eval_rule(csp_rt_t* st, int);
extern index_t csp_react(csp_rt_t* st);
extern index_t csp_cycle(csp_rt_t* st);   // one cycle: mixes ROM/RAM modes
extern void    csp_undo(csp_rt_t* st);
extern void    csp_commit(csp_rt_t* st);
extern void    csp_commit_values(csp_rt_t* st);

extern void csp_set_value(csp_rt_t* st, index_t n, value_t v);
extern void csp_set_ivalue(csp_rt_t* st, index_t n, ivalue_t v);
extern void csp_set_fvalue(csp_rt_t* st, index_t n, fvalue_t v);

extern void csp_pstate_save(csp_rt_t* st, csp_pmark_t* pm);
extern void csp_pstate_restore(csp_rt_t* st, csp_pmark_t* pm);

extern int csp_parse_expr(csp_rt_t* st, const token_t* tv, size_t* num_toks,
			  rentry_t* result);
extern int csp_parse_const_expr(csp_rt_t* st, const token_t* tv, size_t* num_toks,
				rentry_t* result);
//
extern index_t csp_new_decl(csp_rt_t* st,const tstr_t* name, decl_t op,int sys);
// Re-derive ps.nstr (and drop the walk cache) after ps.strp moved from outside
// new_string -- ROM activation, EEPROM load, /clear, undo.
extern void csp_str_recount(csp_rt_t* st);
// Derive ps.strp from the OP_SEGMENT runs, after instructions arrive from an
// image or an EEPROM patch.
extern void csp_str_resize(csp_rt_t* st);
// Take string segment k (a DECL_SEGMENT run in the decl pool) if it is not
// there yet. Also used by the EEPROM load, which has to make room before the
// stored bytes can land.
extern int str_seg_ensure(csp_rt_t* st, unsigned k);
extern index_t csp_lookup_decl(csp_rt_t* st, const tstr_t* name);
// #param overrides: shadow = the RAM declaration that SETS param `di`;
// target = the param a RAM declaration sets. See apply_param_overrides.
extern index_t csp_param_shadow(csp_rt_t* st, index_t di);
extern index_t csp_param_target(csp_rt_t* st, index_t di);

// One decoded settings entry. The two pointers aim INTO st->settings, so they
// are valid until the next csp_settings_record -- a caller that keeps one past
// that is reading whatever moved into its place.
typedef struct {
    const char* path;    // "Kp", "Led", "sys.NodeID" -- NOT nul-terminated
    uint8_t     plen;
    uint8_t     part;    // csp_part_t
    uint8_t     vt;      // vtype_t of the value
    uint8_t     res;     // declared width in bits, for the shape check
    value_t     val;     // scalar value (vt != V_STRING)
    const char* str;     // characters (vt == V_STRING), else NULL
    uint8_t     slen;
} csp_setting_t;

// Record what an IMMEDIATE write set, so /save can keep it. Rules never reach
// here: a rule writing a config part is the program doing its job, not someone
// configuring the unit. Returns -1 when the store is full.
extern int  csp_settings_record(csp_rt_t* st, xindex_t ix,
				csp_part_t part, value_t v);
// Lay the store over the declarations. Called from csp_rt_start, BEFORE
// csp_setup configures any hardware -- see doc/EEPROM.md.
extern void csp_settings_apply(csp_rt_t* st);
// Read entry `n` (0-based). Returns 0 at the end of the store.
extern int  csp_settings_get(csp_rt_t* st, int n, csp_setting_t* sp);
// One setting by its path TEXT -- no declarations needed. See csp_boot_pick.
extern int  csp_settings_find(csp_rt_t* st, const char* path, uint8_t plen,
			      csp_setting_t* sp);
// Read sys.Boot out of the settings store into st->boot_want. Call after the
// store has been read (csp_eeprom_peek) and BEFORE csp_load_rom.
extern void csp_boot_pick(csp_rt_t* st);
// Does this entry's path still resolve in the running program? An orphan is
// kept and not applied -- the next firmware may reintroduce the name.
extern int  csp_settings_resolve(csp_rt_t* st, const csp_setting_t* sp,
				 xindex_t* ixp, index_t* objp);
// A value by the name /state gives it -- X, s1.X, X[2], s1.X[2] -- to its
// declaration, object-qualified, and its object (0: global). 1 if found.
extern int  csp_name_resolve(csp_rt_t* st, const char* p, uint8_t len,
			     xindex_t* ixp, index_t* objp);
// Set it, as `> Name = value' would, a #param recorded as a setting. kind is
// CSP_NV_* (csp_reply.h), u the bits, str/slen a string's characters. With
// apply 0 only checked. 0, or -1 no such value, -2 the wrong kind or not a
// value, -3 no room for the string.
extern int  csp_name_set(csp_rt_t* st, const char* name, uint8_t nlen,
			 uint8_t kind, uint32_t u, const char* str,
			 uint8_t slen, int apply);
// Read it now: its kind and bits (a float as IEEE bits, a string's handle).
// 0, or -1 no such value, -2 not a value.
extern int  csp_name_get(csp_rt_t* st, const char* name, uint8_t nlen,
			 uint8_t* kind, uint32_t* u);
extern void csp_settings_clear(csp_rt_t* st);
#define CSP_SET_ORPHAN  0   // the path names nothing in this firmware
#define CSP_SET_REFUSED 1   // it does, but the width or type moved
#define CSP_SET_LIVE    2   // applied
extern int  csp_settings_status(csp_rt_t* st, const csp_setting_t* sp);
extern int  csp_settings_covers(csp_rt_t* st, index_t di);
// In csp_print.c, where the disassembler already needed it.
extern rostring_t csp_part_name(csp_part_t part);

// backend port (linux/arduino/LPCopen/FreeRTOS)
extern uint32_t csp_time_ms(void);
extern unsigned long csp_time_us(void);
#if defined(CSP_HAVE_FIRED)
extern int      csp_clock_held;     // /clock, in csp_repl.c
extern uint32_t csp_clock_ms;
#endif
extern void csp_setup(csp_rt_t* st);
extern void csp_input(csp_rt_t* st);

// --- interrupts: the two board hooks -----------------------------------------
//
// RULES NEVER RUN IN INTERRUPT CONTEXT. The arena is not re-entrant, so an ISR
// does one thing -- OR its bit into a pending word -- and the cycle reads that
// word once, in the input phase, exactly as csp_input_timer reads the clock.
//
// attach: arm `slot` (0..CSP_MAX_EVENTS-1) for this declaration's pin on this
// trigger. 0 when armed, -1 when the silicon cannot -- a pin with no interrupt,
// a channel already taken, a level trigger on a part that has only edges. A
// refusal is reported once at setup and the source stays quiet; it is NOT an
// error that stops the program, because the same source file is meant to run on
// more than one board.
extern int csp_board_irq_attach(csp_rt_t* st, index_t ix, trigger_t trig,
				uint8_t slot);
// take: read AND CLEAR the pending set. Bit `slot` means that source fired at
// least once since the last call -- at least, not exactly: two edges inside one
// cycle are one `fired`, which is what an edge-triggered bit can say.
extern uint32_t csp_board_irq_take(csp_rt_t* st);

// Arm every declared source. Called from csp_setup, after the pins are
// configured -- arming an interrupt on a pin that is still at its reset default
// is arming it on whatever the pin happened to be.
extern void csp_setup_events(csp_rt_t* st);
// One cycle's worth: clear last cycle's `fired`, deal out this cycle's pending
// bits, and wake the rules that read them. The counterpart to csp_input_timer.
extern void csp_input_event(csp_rt_t* st);
// Which slot a declaration got, -1 if it is not a source. For /state, which
// needs it to say whether the board actually armed this one.
extern int csp_event_slot(csp_rt_t* st, index_t ix);
extern void csp_output(csp_rt_t* st);
// common timer processing 
// Frames drained per csp_input. A bound is required: an idle bus costs one
// failed recv, a saturated one must not starve the cycle.
#ifndef CSP_CAN_RX_BURST
#define CSP_CAN_RX_BURST 8
#endif

// The same bound for datagrams, and it means something else. A CAN burst
// DELIVERS eight frames -- they carry different ids and feed different buffers.
// A UDP burst drains one port into one buffer, so all but the last are DROPPED
// (see csp_buf_input for why that is the right semantics), and the bound is
// only there so a flood cannot own the cycle. Higher than CAN's for that
// reason: an idle port still costs exactly one failed recv.
//
// There is no MTU constant to go with it: a datagram is read straight into the
// buffer it feeds, so the declared size IS the limit and a longer one is
// truncated -- which is what recv does anyway.
// Chunks a route moves per cycle. A bound is required for the same reason every
// other burst here has one -- a fast source must not own the cycle -- and it is
// larger than the frame bursts because this is where the throughput went: a
// relay written as RULES managed four bytes a cycle.
//
// NOTHING BLOCKS. A push that fails leaves the chunk in the sink with BUF_F_TX
// set, so the ordinary output pass retries it next cycle, and the route stops
// for this one. Waiting for a link to drain would stall the whole machine.
#ifndef CSP_ROUTE_BURST
#define CSP_ROUTE_BURST 16
#endif

#ifndef CSP_UDP_RX_BURST
#define CSP_UDP_RX_BURST 32
#endif

// CAN. The core owns the frame logic (id -> buffer, bit packing, dirty
// tracking) and calls down to three driver hooks. A driver with no bus links
// the weak no-op versions in csp_can_none.c and everything above still works.
//   csp_can_recv: 1 = a frame was read, 0 = nothing pending, -1 = error.
//   csp_can_send: 0 = sent, -1 = error.
extern int  csp_can_init(csp_rt_t* st);
extern int  csp_can_recv(csp_rt_t* st, uint32_t* id, uint8_t* data, uint8_t* len);
extern int  csp_can_send(csp_rt_t* st, uint32_t id, const uint8_t* data, uint8_t len);
// Called from the driver's csp_input/csp_output.
extern void csp_can_input(csp_rt_t* st);
extern void csp_can_output(csp_rt_t* st);
// 1 if the program has an INBOUND anything -- a frame, a datagram, a stream, a
// sensor read -- i.e. the driver loop must keep running even with no timers and
// nothing changing.
//
// Named csp_can_active until 2026-09-09, which its own comment had already
// stopped meaning.
extern int  csp_io_active(csp_rt_t* st);

// --- the other three transports ---------------------------------------------
//
// Same shape as CAN and for the same reason: the core owns the buffer logic --
// which endpoint feeds which buffer, the bit packing, the dirty tracking -- and
// calls down to hooks a port implements. Every hook below has a weak do-nothing
// default in src/csp_transport.c, so a port that implements none of them links
// and a program using them runs and stays quiet.
//
// UDP is ASYNCHRONOUS, like CAN: datagrams arrive on their own.
//   csp_udp_recv: 1 = a datagram was read, 0 = nothing pending, -1 = error.
//   csp_udp_send: 0 = sent, -1 = error.
//
// csp_udp_recv takes an ACCEPTED SENDER: 0 for anyone, otherwise the only peer
// whose datagrams it may return. The test is down here rather than in the core
// because the datagram is read straight into the buffer's own shadow -- there
// is no staging array -- so one from the wrong peer must never be read there at
// all. It would overwrite the last good datagram with bytes nothing is going to
// mark. A port answers with the sender it can see; one that cannot see a sender
// ignores the argument and says so in its own comment.
// How many datagram ports one node can bind. In the shared file rather than in
// a port, because that is where the array it sizes now lives.
#ifndef CSP_UDP_MAXSOCK
#define CSP_UDP_MAXSOCK 4
#endif
#ifndef CSP_TCP_MAXSOCK
#define CSP_TCP_MAXSOCK 4
#endif

// Enumerated in open order, -1 past the end: a port is bound on FIRST USE, so a
// set collected once at start would be empty. A main loop that waits on
// descriptors walks this every time round.
extern int csp_udp_pollfd(int slot);
// The same for TCP's listening sockets and connections (port/csp_tcp.c).
extern int csp_tcp_pollfd(int slot);

extern int csp_udp_open(csp_rt_t* st, uint16_t port);
// Same, but the port is a BUS: several nodes bind it and each gets a copy of
// every broadcast. A port opens itself on first use, so nothing calls this
// directly -- csp_udp_recv does, from the address the declaration carried.
extern int csp_udp_open_bus(csp_rt_t* st, uint16_t port, int bus);
extern int csp_udp_recv(csp_rt_t* st, uint16_t port, uint32_t accept,
			uint8_t* data, uint16_t* len);
extern int csp_udp_send(csp_rt_t* st, uint32_t addr, uint16_t port,
			const uint8_t* data, uint16_t len);

// TCP is UDP's surface over a STREAM, and the difference is what the hooks have
// to promise.
//
//   A DATAGRAM IS WHOLE OR ABSENT. A stream is bytes, so csp_tcp_recv returns
//   as many as have arrived -- up to *len -- and says how many in *len. A
//   record split across two segments arrives split, and `.dlc` is where that
//   shows. Fixed-size records are the assumption for now; a length prefix or a
//   separator is what makes them whole, and neither is built.
//
//   NOTHING IS EVER DROPPED. UDP throws away what it cannot take because a
//   newer datagram supersedes an older one; a byte has no newer version of
//   itself, and the bytes left in the kernel ARE the back-pressure that makes
//   it a stream. So csp_tcp_recv takes what fits and leaves the rest.
//
//   THE CONNECTION IS THE PORT'S BUSINESS. An `in` buffer listens and accepts;
//   an `out` buffer connects. Both are non-blocking and both retry, so a peer
//   that is not up yet is not an error -- it is a 0 from recv and a -1 from
//   send, which is the same thing a quiet bus looks like.
//
// csp_tcp_recv: 1 = bytes were read, 0 = nothing pending, -1 = no endpoint.
// csp_tcp_send: 0 = written, -1 = no connection yet. With addr 0 it answers
// whoever called in, and with nobody on the line the bytes go nowhere and that
// is a 0 too: there is no one to keep them for, and holding them would hand
// stale output to the next caller.
// csp_tcp_close: hang up the port's connection; a listening port listens on.
extern int csp_tcp_recv(csp_rt_t* st, uint16_t port, uint32_t accept,
			uint8_t* data, uint16_t* len);
extern int csp_tcp_send(csp_rt_t* st, uint32_t addr, uint16_t port,
			const uint8_t* data, uint16_t len);
extern void csp_tcp_close(csp_rt_t* st, uint16_t port);

// UART: a STREAM like TCP, and the same two promises -- take what has arrived,
// keep what will not fit. What it does NOT have is a connection: a wire is
// either there or quiet, and there is no way to tell which. So a UART never
// reports an error for "nobody is talking"; it reports 0, the same as a bus
// with nothing on it.
//
// `xref` is TR_UART_XREF(unit, baud). Baud 0 leaves the board's own setting.
extern int csp_uart_open(csp_rt_t* st, uint32_t xref);
extern int csp_uart_recv(csp_rt_t* st, uint32_t xref, uint8_t* data,
			 uint16_t* len);
extern int csp_uart_send(csp_rt_t* st, uint32_t xref, const uint8_t* data,
			 uint16_t len);
// /state: a line per serial port the host was given, `uart 0 /dev/pts/7`.
// Nothing on a board.
extern void csp_uart_show(void);

// SMS (TR_SMS). The runtime side, in csp_transport.c: the sender check against
// the #param named by `xref`, a message in as one line, bytes out gathered into
// messages -- an answer to the number that asked, an event to every number on
// the list -- and a cap on how many go out an hour.
extern void csp_sms_tick(csp_rt_t* st, uint32_t xref);
extern int  csp_sms_recv(csp_rt_t* st, uint32_t xref, uint8_t* data,
			 uint16_t* len);
extern int  csp_sms_send(csp_rt_t* st, uint32_t xref, const uint8_t* data,
			 uint16_t len);
// And the MODEM, which a port provides (weak no-op defaults): one message in
// -- 1 with `from` and `text` filled and NUL-terminated, 0 for none -- and one
// out, 0 when it went. Text is plain ASCII; the modem layer converts.
extern int  csp_sms_modem_recv(char* from, uint16_t from_size,
			       char* text, uint16_t text_size);
extern int  csp_sms_modem_send(const char* to, const char* text);
// The SIM PIN the program names, "" for none: what the modem layer sends with
// AT+CPIN when the card asks. Kept up to date by csp_sms_tick.
extern const char* csp_sms_pin(void);
// Stepped every cycle, whether or not a message is waiting to be taken: the
// modem's own work (sending, listing) must not stall behind a busy editor.
extern void csp_sms_modem_poll(void);
// Counters for /state: messages refused (sender not on the list) and messages
// not sent (over the hourly cap).
extern uint32_t csp_sms_refused(void);
extern uint32_t csp_sms_capped(void);

// WHAT THE NODE HAS of each transport, for /dump info: a bit per unit it can
// really drive -- bit b for i2c/spi bus b, uart unit b -- and bit 0 alone for
// a transport without units (can, udp, tcp, sms, onewire). 0 is the NULL
// DEVICE: the weak defaults in csp_transport.c, which take a program naming
// the transport and never deliver -- .rx stays false, inputs stay 0, what is
// sent goes nowhere.
//
// Weak 0 in csp_transport.c; the file that implements a transport for real
// defines its own beside it, inside the same #if, so the answer is what is
// LINKED and not what a table says. Called from another translation unit
// than the defaults (csp_repl.c) for the reason csp_transport.c gives.
extern uint32_t csp_have_can(void);
extern uint32_t csp_have_udp(void);
extern uint32_t csp_have_tcp(void);
extern uint32_t csp_have_uart(void);
extern uint32_t csp_have_i2c(void);
extern uint32_t csp_have_spi(void);
extern uint32_t csp_have_onewire(void);
extern uint32_t csp_have_sms(void);

// NOT A HOOK: a port that can WAIT on its transport says so its own way. The
// host has csp_can_pollfd() and csp_udp_pollfd(slot) in port/csp_linux.c, used
// by the loop in that same file and declared nowhere -- a board has no fds and
// would have nothing to implement. It is written down here because the shape is
// the thing a TCP or UART transport would copy: enumerate, and re-read every
// time round, because an endpoint opens on first use.
//
// Those two would not copy the DROP, though. Dropping what it cannot read is
// right for UDP because a datagram is a whole message and a stale one is worth
// nothing; a stream has no boundaries to drop on, and bytes left unread ARE the
// back-pressure that makes it a stream.

// --- the console wire --------------------------------------------------------
//
// Two rings, both in src/csp_console.c, both sized by CSP_CONSOLE_BYTES. At 0 --
// the default -- there are no rings, the calls below compile to nothing, and a
// program declaring `console` or `repl` runs and never delivers, exactly the way
// a program naming a bus the board does not have runs. A board that wants a
// remote console defines the size.
//
// The two calls a PORT makes, and they are the only two lines a port adds:
//
//   csp_repl_tap(c)         in csp_print_char, first thing: record what the
//                           interpreter printed. Non-consuming -- the port
//                           still prints it, because a node with a terminal
//                           attached wants to see its own output.
//
//   csp_con_input(st, c)    IN PLACE OF csp_line_input, wherever a port reads a
//                           byte off its console: the escape and the diversion
//                           first, the line editor otherwise. At 0 bytes it IS
//                           csp_line_input.
//
// THE ESCAPE LIVES HERE, behind csp_con_input, and that is deliberate: while the
// console is diverted every keystroke belongs to the far end, so the local REPL
// is unreachable -- and if it is the RELAYING RULE that is wrong, there is no
// way back at all short of a reset. So the one thing that must keep working
// cannot be written in CandySpeak. It is one character compare in front of
// everything else, which is where telnet's ^], minicom's ^A and ssh's ~. all
// live, for the same reason.
#ifndef CSP_CONSOLE_BYTES
#define CSP_CONSOLE_BYTES 0
#endif

// The two rings, named for where the bytes CAME FROM. Also the bit positions of
// the csp_con_wire mask.
#define CON_KEYS 0             // typed at the serial port
#define CON_OUT  1             // printed by the interpreter

// ^] -- telnet's, and free: no editor binding uses it.
#ifndef CSP_CONSOLE_ESCAPE
#define CSP_CONSOLE_ESCAPE 0x1d
#endif

extern void csp_repl_tap(char c);
// Which ends a buffer is attached to right now, bit per CON_*. Recomputed by
// csp_buf_input each cycle, so it follows a /undo that drops the declaration.
extern void csp_con_wire(uint8_t mask);
#if CSP_CONSOLE_BYTES > 0
extern void csp_con_input(csp_rt_t* st, char c);
#else
// A MACRO when the console is off, not a stub function: a stub would make
// csp_console.o reference csp_line_input, and the small link-a-few-files tests
// (tests/flash_guard.c and friends) would have to drag csp_line.c in for a call
// that does nothing. The ports that use this already include csp_line.h.
#define csp_con_input(st, c) csp_line_input(&(st)->line, (c))
#endif
// Is the console diverted right now? For /state, which is the only thing that
// can tell a user why their keystrokes are going nowhere.
// Room for another keystroke -- csp_line_space's counterpart for the diverted
// path. A port's read loop must honour BOTH, or a paste larger than the ring is
// lost without a word.
extern int  csp_con_space(void);
// How many bytes this end of the wire can take right now. A route asks before
// it pulls, because what it pulls and cannot hand on is gone.
extern uint16_t csp_con_room(csp_rt_t* st, int which);
extern int  csp_con_space(void);
extern int  csp_con_diverted(void);
// Did the line being run come in over a route (telnet, a CAN relay) rather
// than from the port's own console? /quit from there hangs up instead of
// ending the node: csp_con_hangup asks, and csp_con_hangup_due says when the
// output ring has drained and the route's connection may be closed.
extern int  csp_con_remote(void);
extern void csp_con_hangup(void);
extern int  csp_con_hangup_due(void);
// Bytes the tap could not keep, because the ring was full while nothing was
// draining it. Reported rather than papered over: a listing with a silent hole
// in it is worse than one that says how big the hole was.
extern uint32_t csp_con_lost(void);
// Called from csp_buf_input/csp_buf_output; not a port hook.
extern int  csp_con_take(int which, uint8_t* data, uint16_t* len);
extern void csp_con_show(const uint8_t* data, uint16_t len);
extern void csp_con_feed(csp_rt_t* st, const uint8_t* data, uint16_t len);

// THE PRINT CONTEXT, for a modem on the interpreter's output. What is printed
// while a command from a message runs answers that message; what the rules
// print during the cycle is an event; anything else -- the prompt, the echo,
// a command typed at the console -- is nobody's business but the console's.
// The console writes a marker byte into CON_OUT where the context changes, and
// only while a route from `repl` to `sms` exists (csp_con_sms_wire); every
// other reader of the tap sees the plain stream it always has.
#define CON_CTX_LOCAL  0
#define CON_CTX_CYCLE  1
#define CON_CTX_SMS    2
#define CON_MARK(ctx)  ((uint8_t)(0x10 + (ctx)))   // DLE, DC1, DC2
#define CON_IS_MARK(c) (((uint8_t)(c) >= 0x10) && ((uint8_t)(c) <= 0x12))
extern void csp_con_ctx(uint8_t ctx);
extern void csp_con_sms_wire(uint8_t on);
// A message fed to the interpreter as ONE line, and only into an empty
// editor: room is all of it or nothing. The line it makes is flagged
// (st->line.from_sms) until csp_line_done.
extern uint16_t csp_con_sms_room(csp_rt_t* st);
extern void csp_con_feed_sms(csp_rt_t* st, const uint8_t* data, uint16_t len);

// I2C and SPI are SYNCHRONOUS -- we are the master -- and the pair is
// deliberately split so a transfer can overlap the cycle that started it:
//
//   csp_output   csp_*_start(...)   ->  0 started, -1 busy or no bus
//   csp_input    csp_*_done(...)    ->  1 complete, 0 in flight, -1 failed
//
// `data` is the buffer's own storage and the driver may write into it directly
// (DMA lands there); it stays put for the life of the program. A port with no
// DMA is free to do the transfer inside _start and report 1 immediately from
// _done -- the sequencing is the same, it just costs the loop time.
// SocketCAN, shared by every port that runs on Linux (port/csp_socketcan.c).
// The port supplies csp_can_recv/send; these are what it reaches a REAL bus
// with, and what it falls back FROM -- csp_linux.c tries its -F stimulus queue
// first, csp_webots.c the keyboard. Opening with a NULL or empty name is not an
// error: it means no bus was asked for, and a program declaring CAN then parses
// and runs dry.
extern int csp_socketcan_open(const char* iface);
extern int csp_socketcan_fd(void);
extern int csp_socketcan_recv(uint32_t* id, uint8_t* data, uint8_t* len);
extern int csp_socketcan_send(uint32_t id, const uint8_t* data, uint8_t len);

// RAW BYTES INTO AN INPUT BUFFER, from whatever brought them. The bytes go to
// the SHADOW half so the commit can tell what changed, `.rx` is raised by that
// commit, and the fields are marked -- which is the whole arrival contract, in
// one call, for a port that has a device but no transport. port/csp_webots.c is
// the first caller outside the runtime.
extern void csp_buf_deliver(csp_rt_t* st, index_t b, const uint8_t* data,
			    uint16_t n);

extern int csp_i2c_start(csp_rt_t* st, uint32_t xref, uint8_t* data,
			 uint16_t len, int is_read);
extern int csp_i2c_done(csp_rt_t* st, uint32_t xref, uint16_t* len);
extern int csp_spi_start(csp_rt_t* st, uint32_t xref, uint8_t* data,
			 uint16_t len, int is_read);
extern int csp_spi_done(csp_rt_t* st, uint32_t xref, uint16_t* len);

// 1-Wire, the same split as I2C. `rom` is the device's ROM id as the bus
// sends it: family code first, CRC last. start asks every device on the pin
// to convert (one conversion serves them all) and returns 0, or -1 with no
// bus; done answers 0 while the conversion runs (750 ms for a DS18B20 at 12
// bits), then reads this device's scratchpad -- 1 with the first *len bytes
// in data, -1 if it did not answer or its CRC was wrong.
extern int csp_onewire_start(csp_rt_t* st, uint32_t xref, const uint8_t* rom,
			     uint8_t* data, uint16_t len);
extern int csp_onewire_done(csp_rt_t* st, uint32_t xref, const uint8_t* rom,
			    uint8_t* data, uint16_t* len);
// /onewire: every ROM id on a pin, one call each. Returns the count, or -1
// with no bus. Weak default: -1.
extern int csp_onewire_search(uint8_t port, uint8_t pin,
			      void (*found)(const uint8_t* rom));

// One pass over every buffer with a transport EXCEPT CAN. A driver calls both
// these and csp_can_input/output, which are a separate pair and not old names
// for these: CAN arrives by frame id and is dispatched to whichever buffers
// carry that id, which is a different walk from "ask each buffer's endpoint".
extern void csp_buf_input(csp_rt_t* st);
extern void csp_buf_output(csp_rt_t* st);
// The #routes, moved after every rule has run. Called from csp_buf_output.
extern void csp_route_run(csp_rt_t* st);

extern void csp_input_timer(csp_rt_t* st);
extern void csp_output_timer(csp_rt_t* st);

// eeprom save/load (csp_eeprom.c)
extern int csp_eeprom_save(csp_rt_t* st);
extern int csp_eeprom_load(csp_rt_t* st);
// The settings section ALONE, for the boot path: sys.Boot has to be read before
// csp_load_rom chooses an image. Silent on failure; the caller then boots with
// no preference and csp_eeprom_load reports the real problem later.
extern int csp_eeprom_peek(csp_rt_t* st);
extern int csp_eeprom_size(csp_rt_t* st);   // bytes THIS program needs to save
extern int csp_eeprom_emit(csp_rt_t* st,
			   int (*put)(const void* buf, size_t len));
extern int csp_eeprom_stored(void);         // bytes the store holds now, or -1
extern int csp_eeprom_clear(csp_rt_t* st);

// stack check/debug
extern int stack_used();
// Stack watch (diagnostic): worst-ever margin between the stack pointer and the
// arena top. Sample it anywhere; the deeper the call, the more it is worth.
// Gated behind CSP_STACK_WATCH (the `watch` make target) -- off, the sample
// calls vanish and the runtime carries none of it. See csp_rt.c.
#ifdef CSP_STACK_WATCH
extern char* csp_arena_top;
extern long  csp_stack_low;
extern void* csp_stack_low_fn;

// Survives a reset. Only .bss is cleared by the startup code, so a variable
// placed outside it keeps what it held -- which is the only way to learn
// anything about a fault on a part that answers a crash by starting over.
// Plain statics everywhere else: the section only exists on AVR and gcc, and
// nothing else needs it.
#if defined(__AVR__)
#define CSP_NOINIT __attribute__((section(".noinit")))
#else
#define CSP_NOINIT
#endif
// A RING, not a single slot. One slot always names the most frequently entered
// LEAF -- the millisecond tick, or the console tap that runs once per printed
// character -- because that is genuinely what ran last, and it says nothing
// about how the program got there. Eight entries is a path.
#define CSP_CRASH_TRACE 12
extern void*    csp_crash_ring[CSP_CRASH_TRACE];
extern uint8_t  csp_crash_dir[CSP_CRASH_TRACE];   /* 1 = entered, 0 = returned */
extern uint8_t  csp_crash_at;      /* next slot to write */
extern uint16_t csp_crash_magic;   /* 0xC5AF once main has run at least once */
#define CSP_CRASH_MAGIC 0xC5AFu
extern void  csp_stack_mark(void);
#else
#define csp_stack_mark() ((void)0)
#endif

extern const char  csp_tag(csp_rt_t* st, index_t n);
extern rostring_t csp_fmt_pindir(uint8_t dir);
extern rostring_t csp_fmt_pull(csp_rt_t* st, int ix);
extern rostring_t csp_fmt_pwm(csp_rt_t* st, int ix);
extern rostring_t csp_fmt_vtype(vtype_t vt);
extern rostring_t csp_fmt_endian(vendian_t et);
// The error text itself is not exported: it is a format string that only
// csp_print_error knows how to read (flash on AVR, %s/%d substituted from
// ps.err_args). Print an error with csp_print_error(st).
// Print the current error with %s/%d substituted (light printf, no stdio).
extern void    csp_print_error(csp_rt_t* st);

extern int csp_opcode_to_tok(opcode_t opcode);
extern uint8_t csp_opcode_rtype(opcode_t opcode);
// csp_set_error return 1 if error was set and arguments can be defined!
extern int csp_set_error(csp_rt_t*, csp_err_t);
extern void csp_set_err_arg_tstr(csp_rt_t*, int i, const tstr_t* str);
extern void csp_set_err_arg_rostr(csp_rt_t*, int i, rostring_t str);
extern void csp_set_err_arg_ix(csp_rt_t*, int i, index_t ix);
extern void csp_clr_error(csp_rt_t*);
#if defined(SUPPORT_REACTIVE) && (SUPPORT_REACTIVE==1)
extern void csp_enq_elist(csp_rt_t* st, index_t x);
#endif

// Interactive command handling
#define CSP_CMD_OK       0
#define CSP_CMD_QUIT     1
#define CSP_CMD_NOTFOUND -1
#define CSP_CMD_ERROR    -2

typedef int (*csp_cmd_fn)(csp_rt_t* st, int argc, char* argv[]);

typedef struct {
    rostring_t name;
    rostring_t help;
    csp_cmd_fn fn;
} csp_cmd_t;

extern int csp_cmd_dispatch(csp_rt_t* st, char* cmd);
extern void csp_cmd_help(void);
// /undo: mark where the bump cursors stand, and keep the mark if the line that
// followed actually appended something. See cmd_undo in csp_repl.c.
#if defined(CSP_IMAGE_OVERRIDE)
extern const uint8_t* csp_image_override;   // host: --image=FILE, the ROM
#endif
extern void csp_undo_mark(csp_rt_t* st, csp_undo_t* s);
extern void csp_undo_push(csp_rt_t* st, const csp_undo_t* s);
// Bytes the csp_rt_t struct itself takes -- /memory reports it as `struct`.
extern void csp_set_err_arg_int(csp_rt_t* st, int i, int ival);
// Report a #module/#in/#when left open at the end of a file. 0 when all closed,
// -1 with the error set (innermost first) otherwise.
extern int csp_check_blocks_closed(csp_rt_t* st);
extern uint32_t model_state(void);
// True when decl `di` is the implicit State variable -- the runtime's sticky
// FAILSAFE gate asks, and so does the listing (which must not print it).
extern int state_is_state_var(csp_rt_t* st, index_t ix);
extern int lookup_state(csp_rt_t* st, const tstr_t* name);
// Elements in the array headed by declaration `i` (1 for a plain variable).
extern uint16_t csp_array_len(csp_rt_t* st, index_t i);
// Shared by the tokenizer and the command splitter.
#ifndef ISBLANK
#define ISBLANK(c) (((c) == ' ') || ((c) == '\t'))
#endif
extern int csp_process_line(csp_rt_t* st, char* line);

// eeprom api
// What to CALL the backing store in /save and /load output ("eeprom.db" on the
// host, "EEPROM" on a board). The only platform-specific part of those commands
// -- everything else is shared, so the two print identically.
extern const char* csp_eeprom_name(void);
extern int csp_eeprom_open_read(void);
extern int csp_eeprom_open_write(void);
extern void csp_eeprom_close(void);
extern int csp_eeprom_read(void* buf, size_t len);
extern int csp_eeprom_write(const void* buf, size_t len);
// Backend: bytes of persistent storage this board HAS. Pair it with
// csp_eeprom_size(): RAM can hold more code than you can persist, and code you
// cannot save is only good for testing -- so on a real board this, not
// CSP_CODE_BUDGET, is often the binding limit.
#define CSP_EEPROM_NONE      0u           // board has none: /save can never work
#define CSP_EEPROM_UNBOUNDED 0xFFFFFFFFu  // a host file -- no board ceiling
extern uint32_t csp_eeprom_capacity(void);

// RAM statistics
extern uint32_t csp_system_ram_capacity(void);
extern uint32_t csp_system_ram_used(void);
extern uint32_t csp_system_ram_avail(void);

#ifdef __cplusplus
EXTERN_C_END
#endif

// Poison float on a FIXPOINT build, so a stray float in the firmware fails at
// the line that wrote it instead of dragging in soft-float. Outside the #ifndef
// above on purpose: the guard tracks the VALUE, however it was arrived at, so
// -DUSE_FIXPOINT=1 from a board Makefile is protected the same as the default.
// And `#if defined(X) && (X == 1)`, not `#ifdef X && ...` -- #ifdef takes one
// identifier and silently discards the rest, which made this unconditional and
// poisoned the float targets (ESP32/ESP8266 have USE_FIXPOINT 0) as well.
//
// Only for a BOARD build. The host tools print with printf and the poison would
// fail them at the first %f -- and a host that drags in soft-float costs
// nothing anyway. That is why this lived in the sketch's own csp_config.h
// before the two files were merged.
#if defined(CSP_BOARD) && defined(USE_FIXPOINT) && (USE_FIXPOINT == 1)
#define float   _Pragma("GCC error \"float not allowed\"") float
#define double  _Pragma("GCC error \"double not allowed\"") double
#endif

// THE WORDS, last: gen/csp_words.h carries the prototypes and the generated
// table accessors, and both need csp_rt_t to be complete. Here rather than in
// every caller -- csp.h already defines macros (csp_io_at, csp_ctx_set) that
// expand to them, so a file including csp.h has asked for them whether it says
// so or not.

// The per-type setup leaves. Not static any more: setup_decl is a WORD, so the
// dispatch lives in utils/words.terms and these are what it calls.
// Sys-module names, by number -- see sys_names[] in csp_rt.c.
#define SYSN_SYS     0
#define SYSN_SERIAL  1
#define SYSN_ID      2
#define SYSN_NAME    3
#define SYSN_IMAGE   4
#define SYSN_BOOT    5
#define SYSN_SYSOBJ  6
#define SYSN_NONE    255   /* no name at all -- the END marker */
// C LINKAGE, again: everything below arrived after the EXTERN_C_END above, so
// a C++ translation unit was declaring these with mangled names and finding out
// at link time on the board. gen/csp_words.h opens its own block for the same
// reason.
#ifdef __cplusplus
EXTERN_C_BEGIN
#endif

extern index_t sysdecl(csp_rt_t* st, index_t name_id, index_t type);
extern index_t new_states_block(csp_rt_t* st);

extern int  setup_variable(csp_rt_t* st, index_t ix);
extern int  setup_constant(csp_rt_t* st, index_t ix);
extern int  setup_slot(csp_rt_t* st, index_t ix);
extern void setup_timer(csp_rt_t* st, index_t ix);
extern void setup_digital(csp_rt_t* st, index_t ix);
extern void setup_analog(csp_rt_t* st, index_t ix);
extern int  setup_field(csp_rt_t* st, index_t ix);
extern int  setup_buffer(csp_rt_t* st, index_t ix);

#ifdef __cplusplus
EXTERN_C_END
#endif

#include "csp_words.h"

#endif
