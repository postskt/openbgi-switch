/*
 * This file is part of OpenBGI (https://openbgi.net).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * ops_base.c - the base instructions of the script VM (the main table,
 * opcodes 00 .. 7F), the VM's sprintf, the watch-mode variants of the
 * writing instructions, the dispatchers of the two-byte families and the
 * filling of the handler tables.  Interface: bgi/vm.h.
 *
 * Every handler has the shape  int op(Thread_t* t)  and returns a scheduler
 * code (0 = continue; docs/vm.md lists the others).  The trailing comment on
 * a handler's signature line gives the opcode and the stack effect
 * "inputs → outputs": the inputs in the order the script pushed them (the
 * last one is on top of the stack and is popped first); the outputs as they
 * are pushed, the last one ending on top.
 * Operands that follow the opcode in the code stream (immediates, size
 * bytes, condition codes) are described in the comment above the handler.
 *
 * The handler tables are static data in the original, one set per engine
 * version.  Here Vm_TablesInit fills them at start-up from registration
 * lists (OpEntry_t) for the selected engine profile, so the one binary
 * runs the scripts of several versions.
 */
#include "bgi/vm.h"
#include "bgi/sys.h"
#include "bgi/error.h"
#include "bgi/strutil.h"
#include "bgi/msg.h"
#include "bgi/gfx.h"
#include "bgi/gfx/bmpops.h"
#include "bgi/os.h"
#include <math.h>

// ---- push immediates --------------------------------------------------------

// the signed byte after the opcode, sign-extended
static int Opcode_PushI8(Thread_t* t) // 00: → v
{
	Thread_Push(t, (uint32_t)(int32_t)(int8_t)RdU8(t));
	return 0;
}

// the signed 16-bit word after the opcode, sign-extended
static int Opcode_PushI16(Thread_t* t) // 01: → v
{
	Thread_Push(t, (uint32_t)(int32_t)(int16_t)RdU16(t));
	return 0;
}

static int Opcode_PushI32(Thread_t* t) // 02: → v
{
	Thread_Push(t, RdU32(t));
	return 0;
}

/* the address of a local: the frame pointer minus the 16-bit offset after
 * the opcode, tagged as the thread's data area (VM_TAG_DATA) */
static int Opcode_PushLocalAddr(Thread_t* t) // 04: → ptr
{
	uint32_t n = RdU16(t);
	Thread_Push(t, (Thread_GetFP(t) - n) | VM_TAG_DATA);
	return 0;
}

/* the address of data embedded in the program: this instruction's position
 * plus the signed 16-bit displacement after the opcode, tagged as the
 * thread's code area (VM_TAG_CODE) */
static int Opcode_PushCodeAddr(Thread_t* t) // 05: → ptr
{
	int32_t d = (int16_t)RdU16(t);
	Thread_Push(t, (uint32_t)((int32_t)Thread_CurOpIP(t) + d) | VM_TAG_CODE);
	return 0;
}

/* a jump or call target: this instruction's position plus the signed 16-bit
 * displacement after the opcode, untagged (as "14" .. "16" expect it) */
static int Opcode_PushCodeOff(Thread_t* t) // 06: → addr
{
	int32_t d = (int16_t)RdU16(t);
	Thread_Push(t, (uint32_t)((int32_t)Thread_CurOpIP(t) + d));
	return 0;
}

// ---- loads and stores ------------------------------------------------------

/* read one element through a script pointer.  The size byte after the
 * opcode selects it: 0 a signed byte, 1 a signed 16-bit word, 2 a 32-bit
 * dword.  Any other size byte reads an uninitialised stack slot in the
 * original; here 0 is pushed. */
static uint32_t LoadSized(const uint8_t* p, uint32_t sz)
{
	uint32_t v;
	switch(sz)
	{
		case 0: v = (uint32_t)(int32_t)(int8_t)p[0]; break;
		case 1:
		{
			int16_t s;
			memcpy(&s, p, 2);
			v = (uint32_t)(int32_t)s;
			break;
		}
		case 2: memcpy(&v, p, 4); break;
		default: v = 0; break;
	}
	return v;
}

static int Opcode_Load(Thread_t* t) // 08: ptr → v
{
	uint8_t* p = (uint8_t*)PopPtr(t);
	uint8_t sz = RdU8(t);
	Thread_Push(t, LoadSized(p, sz));
	return 0;
}

/* write `val` through p as the element the size code `sz` selects (0 byte,
 * 1 16-bit word, 2 dword, as in Opcode_Load); any other code writes nothing */
static void StoreSized(uint8_t* p, uint32_t sz, uint32_t val)
{
	switch(sz)
	{
		case 0: p[0] = (uint8_t)val; break;
		case 1:
		{
			uint16_t s = (uint16_t)val;
			memcpy(p, &s, 2);
			break;
		}
		case 2: memcpy(p, &val, 4); break;
		default: break;
	}
}

// store with the size byte after the opcode, leaving the value on the stack
static int Opcode_StoreKeep(Thread_t* t) // 09: ptr, v → v
{
	uint32_t v = Thread_Pop(t);
	uint8_t* p = (uint8_t*)PopPtr(t);
	uint32_t sz = RdU8(t);
	StoreSized(p, sz, v);
	Thread_Push(t, v);
	return 0;
}

// store with the size byte after the opcode
static int Opcode_Store(Thread_t* t) // 0A: v, ptr →
{
	uint8_t* p = (uint8_t*)PopPtr(t);
	uint32_t v = Thread_Pop(t);
	uint32_t sz = RdU8(t);
	StoreSized(p, sz, v);
	return 0;
}

/* copy a literal from the code stream to *ptr: a count byte follows the
 * opcode, then that many bytes (a string constant, typically) */
static int Opcode_StoreInline(Thread_t* t) // 0B: ptr →
{
	uint8_t* p = (uint8_t*)PopPtr(t);
	uint32_t n = RdU8(t);
	RdBytes(t, p, n);
	return 0;
}

/* store cnt values of one size in consecutive elements from *ptr (an array
 * initialiser); the two bytes after the opcode are the size code and the
 * count.  The value pushed first lands at the lowest address. */
static int Opcode_StoreMulti(Thread_t* t) // 0C: ptr, v[cnt] →
{
	static const uint32_t elemSize[3] = {1, 2, 4};
	uint32_t vals[0x100];
	uint32_t sz = RdU8(t), cnt = RdU8(t), i;
	uint8_t* p;
	for(i = 0; i < cnt; i++)
		vals[i] = Thread_Pop(t);
	p = (uint8_t*)PopPtr(t);
	for(i = cnt; i > 0; i--)
	{
		StoreSized(p, sz, vals[i - 1]);
		p += elemSize[sz & 3]; // a size code above 2 reads past the table, as in the original
	}
	return 0;
}

// ---- frame pointer and control flow ---------------------------------------

static int Opcode_PushFp(Thread_t* t) // 10: → fp
{
	Thread_Push(t, Thread_GetFP(t));
	return 0;
}

// a frame pointer at or beyond the end of the data area is a script error
static int Opcode_SetFp(Thread_t* t) // 11: v →
{
	uint32_t v = Thread_Pop(t);
	if(v >= t->dataSize)
	{
		char msg[0x100];
		sprintf(msg, MSG_SP_OUT_OF_RANGE, (unsigned)v);
		ScriptError(msg, t);
	}
	Thread_SetFP(t, v);
	return 0;
}

// a target of 0, or one beyond the end of the code area, is a script error
static int Opcode_Jmp(Thread_t* t) // 14: addr →
{
	uint32_t a = Thread_Pop(t);
	if(a == 0)
		ScriptError(MSG_JUMP_TO_NULL, t);
	if(a >= t->codeSize)
	{
		char msg[0x100];
		sprintf(msg, MSG_IP_OUT_OF_RANGE, (unsigned)a);
		ScriptError(msg, t);
	}
	Thread_SetIP(t, a);
	return 0;
}

/* conditional jump.  The condition byte after the opcode compares v with 0
 * as a signed value (0: != 0, 1: == 0, 2: > 0, 3: >= 0, 4: <= 0, 5: < 0);
 * the jump is taken when the condition holds, and a target beyond the code
 * area is then a script error.  A condition above 5 tests an uninitialised
 * local in the original; here it is never taken. */
static int Opcode_Jcc(Thread_t* t) // 15: v, addr →  (1.667+: v → when cc & 8)
{
	uint8_t cc = RdU8(t);
	uint32_t a;
	int32_t v;
	int take;
	if(gEngine->gen >= GEN_1_667 && (cc & 8))
	{
		int32_t rel = (int16_t)RdU16(t);
		a = (uint32_t)((int32_t)Thread_CurOpIP(t) + rel);
		v = (int32_t)Thread_Pop(t);
		cc &= 7;
	}
	else
	{
		a = Thread_Pop(t);
		v = (int32_t)Thread_Pop(t);
	}
	switch(cc)
	{
		case 0: take = v != 0; break;
		case 1: take = v == 0; break;
		case 2: take = v > 0; break;
		case 3: take = v >= 0; break;
		case 4: take = v <= 0; break;
		case 5: take = v < 0; break;
		default: take = 0; break;
	}
	if(take)
	{
		if(a >= t->codeSize)
		{
			char msg[0x100];
			sprintf(msg, MSG_IP_OUT_OF_RANGE, (unsigned)a);
			ScriptError(msg, t);
		}
		Thread_SetIP(t, a);
	}
	return 0;
}

/* push the return address (the instruction after this one) on the frame
 * stack in the data area, then jump as "14" does; a frame stack that would
 * run past the data area is a script error */
static int Opcode_Call(Thread_t* t) // 16: addr →
{
	uint32_t a = Thread_Pop(t);
	if(a == 0 || a == 0xffffffffu)
		return 0;
	if(Thread_GetFP(t) + 4 >= t->dataSize)
		ScriptError(MSG_STACK_FULL, t);
	FramePush(t, Thread_CurOpIP(t) + 1);
	if(a >= t->codeSize)
	{
		char msg[0x100];
		sprintf(msg, MSG_IP_OUT_OF_RANGE, (unsigned)a);
		ScriptError(msg, t);
	}
	Thread_SetIP(t, a);
	return 0;
}

/* return to the address on the frame stack; at the outermost frame (the
 * start of the thread's part of the data area) the thread ends */
static int Opcode_Ret(Thread_t* t) // 17: →
{
	if(Thread_GetFP(t) <= t->dataBase)
		return 4; // outermost frame: the thread ends
	Thread_SetIP(t, FramePop(t));
	return 0;
}

// ---- arithmetic (b is on top) ----------------------------------------------

/* defines the handler of a binary operator: it pops b (the top of the
 * stack) and a, and pushes `expr`, an expression in the uint32_t values a
 * and b (the signed operators cast inside it).  The comparisons and the
 * logical operators push 0 or 1. */
#define BINOP(name, expr)                              \
	static int name(Thread_t* t) /* a, b → a op b */ \
	{                                                  \
		uint32_t b = Thread_Pop(t), a = Thread_Pop(t); \
		Thread_Push(t, (uint32_t)(expr));              \
		return 0;                                      \
	}

BINOP(Opcode_Add, a + b)                   // 20: a, b → a + b
BINOP(Opcode_Sub, a - b)                   // 21: a, b → a - b
BINOP(Opcode_Mul, (int32_t)a*(int32_t)b)   // 22: a, b → a * b (the low 32 bits)
BINOP(Opcode_And, a& b)                    // 25: a, b → a & b
BINOP(Opcode_Or, a | b)                    // 26: a, b → a | b
BINOP(Opcode_Xor, a ^ b)                   // 27: a, b → a ^ b
BINOP(Opcode_Shl, a << (b & 31))           // 29: a, b → a << b (the count masked to 5 bits, as the x86 does)
BINOP(Opcode_Shr, a >> (b & 31))           // 2A: a, b → a >> b (logical)
BINOP(Opcode_Sar, (int32_t)a >> (b & 31))  // 2B: a, b → a >> b (arithmetic)
BINOP(Opcode_Eq, a == b)                   // 30: a, b → a == b
BINOP(Opcode_Ne, a != b)                   // 31: a, b → a != b
BINOP(Opcode_Le, (int32_t)a <= (int32_t)b) // 32: a, b → a <= b (signed)
BINOP(Opcode_Ge, (int32_t)a >= (int32_t)b) // 33: a, b → a >= b (signed)
BINOP(Opcode_Lt, (int32_t)a < (int32_t)b)  // 34: a, b → a < b (signed)
BINOP(Opcode_Gt, (int32_t)a > (int32_t)b)  // 35: a, b → a > b (signed)
BINOP(Opcode_Land, (a != 0 && b != 0))     // 38: a, b → a && b
BINOP(Opcode_Lor, (a != 0 || b != 0))      // 39: a, b → a || b

/* signed division; a zero divisor gives -1 instead of a fault.  INT_MIN /
 * -1 overflows: the original's idiv faults, here the C division's behaviour
 * is undefined (a trap on x86 as well). */
static int Opcode_Div(Thread_t* t) // 23: a, b → a / b
{
	int32_t b = (int32_t)Thread_Pop(t), a = (int32_t)Thread_Pop(t);
	Thread_Push(t, b == 0 ? 0xffffffffu : (uint32_t)(a / b));
	return 0;
}

// signed remainder (the sign of the dividend); a zero divisor gives -1
static int Opcode_Mod(Thread_t* t) // 24: a, b → a % b
{
	int32_t b = (int32_t)Thread_Pop(t), a = (int32_t)Thread_Pop(t);
	Thread_Push(t, b == 0 ? 0xffffffffu : (uint32_t)(a % b));
	return 0;
}

static int Opcode_Not(Thread_t* t) // 28: a → ~a
{
	Thread_Push(t, ~Thread_Pop(t));
	return 0;
}

static int Opcode_Lnot(Thread_t* t) // 3A: a → !a
{
	Thread_Push(t, Thread_Pop(t) == 0);
	return 0;
}

static int Opcode_Select(Thread_t* t) // 40: c, tv, f → c ? tv : f
{
	uint32_t f = Thread_Pop(t), tv = Thread_Pop(t), c = Thread_Pop(t);
	Thread_Push(t, c ? tv : f);
	return 0;
}

/* a * b / c with a 64-bit intermediate product (signed); a zero divisor
 * gives 0 */
static int Opcode_Muldiv(Thread_t* t) // 42: a, b, c → a * b / c
{
	int32_t c = (int32_t)Thread_Pop(t), b = (int32_t)Thread_Pop(t), a = (int32_t)Thread_Pop(t);
	int64_t p = (int64_t)a * (int64_t)b;
	// the original's 64-bit division by zero raises the CRT's integer-divide exception
	Thread_Push(t, c == 0 ? 0 : (uint32_t)(int32_t)(p / c));
	return 0;
}

// radians per unit of an angle in 16.16 degrees: 2 * pi / (65536 * 360)
#define ANGLE_SCALE 2.663161090079238e-07

// the sine of an angle in 16.16 degrees; the result is 16.16, truncated
static int Opcode_Sin(Thread_t* t) // 48: angle → sin
{
	int32_t a = (int32_t)Thread_Pop(t);
	Thread_Push(t, (uint32_t)(int32_t)(sin((double)a * ANGLE_SCALE) * 65536.0));
	return 0;
}

// the cosine of an angle in 16.16 degrees; the result is 16.16, truncated
static int Opcode_Cos(Thread_t* t) // 49: angle → cos
{
	int32_t a = (int32_t)Thread_Pop(t);
	Thread_Push(t, (uint32_t)(int32_t)(cos((double)a * ANGLE_SCALE) * 65536.0));
	return 0;
}

/* 1.69 build 472 on: atan2(y, x) as an angle in 16.16 degrees, 0 .. 360,
 * measured from the positive x axis towards the positive y axis.  On the
 * y axis (x == 0) the result is 0, 90 or 270 without a computation; the
 * rest is a = atan(y / x) scaled to 16.16 degrees and truncated (-90 .. 90),
 * folded into the right quadrant: x > 0 gives a, plus 360 when y < 0;
 * x < 0 gives 180 + a. */
static int Opcode_Atan2(Thread_t* t) // 43 (1.69/472 on): y, x → angle
{
	int32_t x = (int32_t)Thread_Pop(t);
	int32_t y = (int32_t)Thread_Pop(t);
	const double k = 180.0 / 3.141592653589793 * 65536.0;
	int32_t r;
	if(x == 0)
		r = y == 0 ? 0 : y > 0 ? 0x5a0000
							   : 0x10e0000;
	else
	{
		double a = atan((double)y / (double)x); // the sign of y for x > 0, reversed for x < 0
		if(x > 0)
			r = y < 0 ? 0x1680000 - (int32_t)(a * -k) : (int32_t)(a * k);
		else
			r = 0xb40000 - (int32_t)(a * -k);
	}
	Thread_Push(t, (uint32_t)r);
	return 0;
}

/* the 64-bit arithmetic of "50" .. "54" (1.69 build 472 on): *dst = *a op *b
 * on three script pointers to 64-bit values stored as two little-endian
 * dwords each.  `op` is 0 add, 1 subtract, 2 multiply, 3 divide, 4
 * remainder; division and remainder are signed.  A zero divisor raises the
 * CRT's divide exception in the original; here the result is 0, as is the
 * remainder by -1, and the quotient by -1 is the plain negation (so INT64_MIN
 * cannot overflow the division). */
static void Int64Op(Thread_t* t, int op)
{
	uint32_t* b = (uint32_t*)PopPtr(t);
	uint32_t* a = (uint32_t*)PopPtr(t);
	uint32_t* d = (uint32_t*)PopPtr(t);
	if(!a || !b || !d)
		return;
	int64_t va = (int64_t)(((uint64_t)a[1] << 32) | a[0]);
	int64_t vb = (int64_t)(((uint64_t)b[1] << 32) | b[0]);
	int64_t r;
	switch(op)
	{
		case 0: r = (int64_t)((uint64_t)va + (uint64_t)vb); break;
		case 1: r = (int64_t)((uint64_t)va - (uint64_t)vb); break;
		case 2: r = (int64_t)((uint64_t)va * (uint64_t)vb); break;
		case 3: r = vb == 0 ? 0 : (vb == -1 ? (int64_t)(0 - (uint64_t)va) : va / vb); break;
		default: r = vb == 0 || vb == -1 ? 0 : va % vb; break;
	}
	d[0] = (uint32_t)r;
	d[1] = (uint32_t)((uint64_t)r >> 32);
}
static int Opcode_Add64(Thread_t* t) // 50 (1.69/472 on): dst, a, b →
{
	Int64Op(t, 0);
	return 0;
}
static int Opcode_Sub64(Thread_t* t) // 51 (1.69/472 on): dst, a, b →
{
	Int64Op(t, 1);
	return 0;
}
static int Opcode_Mul64(Thread_t* t) // 52 (1.69/472 on): dst, a, b →
{
	Int64Op(t, 2);
	return 0;
}
static int Opcode_Div64(Thread_t* t) // 53 (1.69/472 on): dst, a, b →
{
	Int64Op(t, 3);
	return 0;
}
static int Opcode_Mod64(Thread_t* t) // 54 (1.69/472 on): dst, a, b →
{
	Int64Op(t, 4);
	return 0;
}

// 1.69 build 472 on: put the string on the clipboard as CF_TEXT; 1 when done
static int Opcode_ClipboardSet(Thread_t* t) // 7E (1.69/472 on): text → ok
{
	const char* text = (const char*)PopPtr(t);
	Thread_Push(t, (uint32_t)OS_ClipboardSetText(text));
	return 0;
}

// ---- memory and strings ----------------------------------------------------

static int Opcode_Memcpy(Thread_t* t) // 60: dst, src, n →
{
	uint32_t n = Thread_Pop(t);
	void* src = PopPtr(t);
	void* dst = PopPtr(t);
	memcpy(dst, src, n); // the original is a forward rep movs; memcpy assumes the ranges do not overlap
	return 0;
}

static int Opcode_Memclr(Thread_t* t) // 61: dst, n →
{
	uint32_t n = Thread_Pop(t);
	void* dst = PopPtr(t);
	memset(dst, 0, n);
	return 0;
}

// only the low byte of the value is used
static int Opcode_Memset(Thread_t* t) // 62: dst, n, val →
{
	uint32_t val = Thread_Pop(t), n = Thread_Pop(t);
	void* dst = PopPtr(t);
	memset(dst, (int)(val & 0xff), n);
	return 0;
}

static int Opcode_Memcmp(Thread_t* t) // 63: a, b, n → eq
{
	uint32_t n = Thread_Pop(t);
	void* b = PopPtr(t);
	void* a = PopPtr(t);
	Thread_Push(t, memcmp(a, b, n) == 0);
	return 0;
}

/* 64: fill an array with one element.  `dst` and `src` are addresses,
 * `size` the element size in bytes and `count` the number of elements;
 * each of the `count` elements at `dst` receives a copy of the element at
 * `src`.  The sound settings of 1.659 ("cnfgwndsnd._bp") use it to
 * initialise its 13-slot index table with -1. */
static int Opcode_ArrayFill(Thread_t* t) // 64: dst, size, count, src →
{
	void* src = PopPtr(t);
	uint32_t count = Thread_Pop(t);
	uint32_t size = Thread_Pop(t);
	void* dst = PopPtr(t);
	uint8_t* d = (uint8_t*)dst;
	uint32_t i;
	if(size == 0 || size > 0x1000)
		return 0;
	for(i = 0; i < count; i++, d += size)
		memcpy(d, src, size);
	return 0;
}

/* 1.529 on: the byte offset of the first occurrence of `pat` in `s`, or -1
 * when there is none.  A plain byte search (the CRT strstr), unlike the
 * Shift-JIS-aware search of "67". */
static int Opcode_Strstr(Thread_t* t) // 66 (1.529 on): s, pat → off
{
	const char* pat = (const char*)PopPtr(t);
	const char* s = (const char*)PopPtr(t);
	const char* f = strstr(s, pat);
	Thread_Push(t, f ? (uint32_t)(f - s) : 0xffffffffu);
	return 0;
}

/* copy src to dst with every occurrence of `old` replaced by `new` (the
 * search steps over Shift-JIS characters); pushes the number of replacements */
static int Opcode_Strreplace(Thread_t* t) // 67: dst, src, old, new → count
{
	char* nw = (char*)PopPtr(t);
	char* old = (char*)PopPtr(t);
	char* src = (char*)PopPtr(t);
	char* dst = (char*)PopPtr(t);
	Thread_Push(t, (uint32_t)StrReplace(dst, src, old, nw));
	return 0;
}

static int Opcode_Strlen(Thread_t* t) // 68: s → len
{
	char* s = (char*)PopPtr(t);
	Thread_Push(t, s ? (uint32_t)strlen(s) : 0u);
	return 0;
}

static int Opcode_Streq(Thread_t* t) // 69: a, b → eq
{
	char* b = (char*)PopPtr(t);
	char* a = (char*)PopPtr(t);
	Thread_Push(t, strcmp(a ? a : "", b ? b : "") == 0);
	return 0;
}

/* The string instructions below take their source and destination from the
 * scripts, which freely pass the same buffer as both: the scenario
 * libraries build every file name with `strcat(buf, buf, "x")`, and a
 * `strcpy(s, s)` follows a lower-casing.  The original hands such calls to
 * the CRT's strcpy / sprintf, which write the output as they read the
 * input and so simply append (or copy nothing).  Another CRT may not: the
 * glibc sprintf clears the destination before it reads the arguments, and
 * `strcat(buf, buf, "_N")` then leaves "_N" (the bust shot "bs_a11_d_N"
 * came out as "_N" in Heptagram's fast forward).  So the results are
 * assembled beside the destination and copied in whole, which is what the
 * original's behaviour amounts to for every overlap the scripts produce. */

// copy `n` bytes (NUL included) assembled from up to three pieces into dst, which may overlap any of them
static void StrAssemble(char* dst, const char* a, size_t la, const char* b, size_t lb, const char* c, size_t lc)
{
	char small[0x200];
	size_t n = la + lb + lc + 1;
	char* tmp = n <= sizeof small ? small : (char*)malloc(n);
	memcpy(tmp, a, la);
	memcpy(tmp + la, b, lb);
	memcpy(tmp + la + lb, c, lc);
	tmp[la + lb + lc] = 0;
	memcpy(dst, tmp, n);
	if(tmp != small)
		free(tmp);
}

static int Opcode_Strcpy(Thread_t* t) // 6A: dst, src →
{
	char* src = (char*)PopPtr(t);
	char* dst = (char*)PopPtr(t);
	if(!dst)
		return 0;
	if(!src)
	{
		*dst = '\0';
		return 0;
	}
	if(dst != src)
	{
		size_t len = strlen(src);
		/* 修复 UTF-8 汉化字符串溢出覆盖 0xf428c 导致菜单/功能键锁死：
		 * scrslct._bp:sub_01ed 在全局内存 0xf41ec 维护 4 个 40 字节选项缓存槽
		 * (0xf41ec..0xf428b)，每个槽 +8 处仅预留 32 字节字符串缓冲，紧邻 0xf428c。
		 * UTF-8 汉字占 3 字节，超过 31 字节会直接写穿 0xf428c。 */
		if(gGlobalMem && gGlobalMemSize >= 0xf4290u &&
		   (uint8_t*)dst >= gGlobalMem + 0xf41ecu &&
		   (uint8_t*)dst < gGlobalMem + 0xf428cu)
		{
			size_t rel = (size_t)((uint8_t*)dst - (gGlobalMem + 0xf41ecu));
			if((rel % 40u) == 8u && len > 31u)
			{
				len = 31u;
				/* 避免在 UTF-8 多字节序列中间截断 */
				while(len > 0 && ((unsigned char)src[len] & 0xC0u) == 0x80u)
					len--;
				memmove(dst, src, len);
				dst[len] = '\0';
				return 0;
			}
		}
		memmove(dst, src, len + 1);
	}
	return 0;
}

// dst receives a followed by b (`strcat(buf, buf, "x")` appends: see StrAssemble)
static int Opcode_Strcat2(Thread_t* t) // 6B: dst, a, b →
{
	char* b = (char*)PopPtr(t);
	char* a = (char*)PopPtr(t);
	char* dst = (char*)PopPtr(t);
	StrAssemble(dst, a, strlen(a), b, strlen(b), "", 0);
	return 0;
}

/* decode the first character of a Shift-JIS string: its code, whether it is
 * a double-byte character, and whether it is one that may not start a line
 * (kinsoku; that flag ends on top) */
static int Opcode_Getchar(Thread_t* t) // 6C: s → ch, dbcs, kinsoku
{
	char* s = (char*)PopPtr(t);
	uint32_t ch;
	int dbcs = SjisGetChar(&ch, s);
	Thread_Push(t, ch);
	Thread_Push(t, (uint32_t)dbcs);
	Thread_Push(t, (uint32_t)IsKinsokuChar(ch));
	return 0;
}

/* "6C" of 1.653 on: the string's encoding is judged from its bytes
 * (TextSniff) and the first character decoded accordingly; `wide` is the
 * full-width flag rather than "two bytes".  From 1.654 on the byte length of
 * the character is pushed first: s → len, ch, wide, kinsoku. */
static int Opcode_Getchar_653(Thread_t* t) // 6C (1.653 on): s → ch, wide, kinsoku
{
	char* s = (char*)PopPtr(t);
	uint32_t ch;
	int wide;
	int len = TextGetCharMode(&ch, &wide, s, TextSniff(s));
	if(gEngine->gen >= GEN_1_654)
		Thread_Push(t, (uint32_t)len);
	Thread_Push(t, ch);
	Thread_Push(t, (uint32_t)wide);
	Thread_Push(t, (uint32_t)IsKinsokuChar(ch));
	return 0;
}

// lower-case the single-byte letters of a Shift-JIS string in place
static int Opcode_Strlwr(Thread_t* t) // 6D: s →
{
	SjisStrLwr((char*)PopPtr(t));
	return 0;
}

// dst receives src enclosed in the character ch on both sides
static int Opcode_Strquote(Thread_t* t) // 6E: dst, src, ch →
{
	uint32_t ch = Thread_Pop(t);
	char* src = (char*)PopPtr(t);
	char* dst = (char*)PopPtr(t);
	char q[8];
	size_t lq = 1;
	if(gTextUtf8 || gTextGbk)
		lq = (size_t)TextPutChar(q, ch); // the quote character as the bytes of the current encoding
	else
		q[0] = (char)ch;
	q[lq] = 0;
	StrAssemble(dst, q, lq, src, strlen(src), q, lq);
	return 0;
}

/*
 * the sprintf of "6F".  The format is scanned once; for every conversion
 * one argument is popped from the evaluation stack in order of appearance:
 * an integer for %d %x %X %c, a script pointer for %s.  "%%" is a literal
 * percent sign.  One flag character (' ', '0', '-', '.') followed by digits
 * is accepted; any other conversion character is a script error, and so are
 * more than 16 conversions.  The original collects the arguments and calls
 * the CRT sprintf once; here each conversion is formatted on its own, which
 * produces the same text.  The text is formatted aside and copied into dst
 * at the end, so that an argument may be the destination itself (the note
 * at StrAssemble above).
 */
static void VmSprintf(Thread_t* t, char* dstOut, const char* fmt)
{
	if(!fmt)
	{
		if(dstOut)
			*dstOut = 0;
		return;
	}
	const char* p = fmt;
	int count = 0;
	char spec[32];
	char out[0x2000]; // the longest text a script formats is a few hundred bytes; a longer one is cut here
	char* dst = out;
	char* const end = out + sizeof out - 1;

	*dst = 0;
	while(*p)
	{
		if(*p != '%')
		{
			if(dst < end)
				*dst++ = *p;
			p++;
			*dst = 0;
			continue;
		}
		{
			const char* start = p;
			const char* q = p + 1;
			char type;
			size_t n;
			if(*q == ' ' || *q == '0' || *q == '-' || *q == '.')
			{
				q++;
				while(*q >= '0' && *q <= '9')
					q++;
			}
			type = *q;
			if(type == 0)
			{
				ScriptError(MSG_FMT_INCOMPLETE, t);
			}
			if(type == '%')
			{
				if(dst < end)
					*dst++ = '%';
				*dst = 0;
				p = q + 1;
				continue;
			}
			n = (size_t)(q - start) + 1;
			if(n >= sizeof spec)
				n = sizeof spec - 1;
			memcpy(spec, start, n);
			spec[n] = 0;
			switch(type)
			{
				case 'd':
				case 'x':
				case 'X':
				case 'c':
				{
					int32_t v = (int32_t)Thread_Pop(t);
					int k = snprintf(dst, (size_t)(end - dst) + 1, spec, v);
					dst += k < 0 ? 0 : k > end - dst ? end - dst
													 : k;
					break;
				}
				case 's':
				{
					const char* s = (const char*)PopPtr(t);
					int k = snprintf(dst, (size_t)(end - dst) + 1, spec, s);
					dst += k < 0 ? 0 : k > end - dst ? end - dst
													 : k;
					break;
				}
				default:
				{
					char msg[0x100];
					sprintf(msg, MSG_FMT_BAD_TYPE, type);
					ScriptError(msg, t);
					break;
				}
			}
			if(count >= 16)
				ScriptError(MSG_FMT_TOO_MANY, t);
			count++;
			p = q + 1;
		}
	}
	if(dstOut)
		memcpy(dstOut, out, (size_t)(dst - out) + 1);
}

/* format into dst (VmSprintf); the arguments of the conversions follow fmt
 * and dst on the stack, the first conversion's nearest the top */
static int Opcode_Sprintf(Thread_t* t) // 6F: args…, dst, fmt →
{
	char* fmt = (char*)PopPtr(t);
	char* dst = (char*)PopPtr(t);
	VmSprintf(t, dst, fmt);
	return 0;
}

// ---- thread-local heap ------------------------------------------------------

/* script error for a request above the profile's local-heap limit (32 MB in
 * 1.69); shared with the global allocation of "80 20" */
void CheckAllocSize(uint32_t size, Thread_t* t)
{
	if(size > gEngine->heapLimit)
	{
		char msg[0x100];
		sprintf(msg, MSG_ALLOC_TOO_BIG, (int)size, (int)gEngine->heapLimit);
		ScriptError(msg, t);
	}
}

/* allocate `size` bytes on the thread's local heap and push the tagged
 * pointer (VM_TAG_HEAP); a size above the heap limit, or a block that would
 * end beyond it, is a script error */
static int Opcode_Lalloc(Thread_t* t) // 70: size → p
{
	uint32_t size = Thread_Pop(t), off;
	CheckAllocSize(size, t);
	off = Thread_HeapAlloc(t, size);
	if(off + size > gEngine->heapLimit)
		ScriptError(MSG_LALLOC_FAILED, t);
	Thread_Push(t, off + VM_TAG_HEAP);
	return 0;
}

/* free a local-heap block.  A pointer outside the thread's heap, or one that
 * does not start an allocated block, is a script error; so `ok` is 1
 * whenever the instruction completes. */
static void LogLfreeErrorNoHeap(Thread_t* t, uint32_t p)
{
	extern void OsSwitch_BootLog(const char* msg);
	uint32_t opIP = Thread_CurOpIP(t);
	ModuleNode_t* m = t->modules;
	const char* modName = "(none)";
	uint32_t modOff = opIP;
	char buf[192];
	while(m && m->base > opIP)
		m = m->next;
	if(m)
	{
		modName = m->name ? m->name : "(null)";
		modOff = opIP - m->base;
	}
	snprintf(buf, sizeof(buf), "[LfreeErr] mod=%s ip=0x%X p=0x%X", modName, (unsigned)modOff, (unsigned)p);
	OsSwitch_BootLog(buf);
}

static int Opcode_Lfree(Thread_t* t) // 71: p → ok
{
	uint32_t p = Thread_Pop(t);
	int ok;
	if((p & VM_TAG_MASK) != VM_TAG_HEAP)
	{
		char msg[0x100];
		LogLfreeErrorNoHeap(t, p);
		sprintf(msg, MSG_NOT_LOCAL_PTR, (unsigned)p);
		ScriptError(msg, t);
	}
	ok = Thread_HeapFree(t, p & VM_OFFSET_MASK);
	if(!ok)
	{
		LogLfreeErrorNoHeap(t, p);
		ScriptError(MSG_LFREE_FAILED, t);
	}
	Thread_Push(t, (uint32_t)ok);
	return 0;
}

// ---- watch mode (debugging aid) --------------------------------------------

/* A script registers memory regions with "75"; while watch mode ("74") is
 * on, every writing instruction checks its destination against them and
 * reports a hit in a message box.  The checked handlers replace the plain
 * ones in the main table (SetWatchMode). */

typedef struct WatchNode // one watched region
{
	uint32_t threadId;      // the thread that registered it
	uint32_t addr;          // tagged script address of its first byte
	uint32_t size;          // bytes
	char name[0x100];       // the label given to "75"
	struct WatchNode* next; // singly linked, newest first
} WatchNode_t;
static WatchNode_t* gWatchList; // the registered regions; Watch_Clear frees them

/* register [addr, addr + size) under `name` for thread t; 1 when added, 0 for
 * an empty region (nothing is registered) */
static int WatchAdd(uint32_t addr, uint32_t size, const char* name, Thread_t* t)
{
	if(size != 0)
	{
		WatchNode_t* w = (WatchNode_t*)BGI_Alloc(sizeof(WatchNode_t));
		w->threadId = Thread_GetId(t);
		w->addr = addr;
		w->size = size;
		strcpy(w->name, name);
		w->next = gWatchList;
		gWatchList = w;
	}
	return size != 0;
}

// drop every watched region (part of the machine's shutdown and reboot)
void Watch_Clear(void)
{
	WatchNode_t *w = gWatchList, *nx;
	while(w)
	{
		nx = w->next;
		BGI_Free(w);
		w = nx;
	}
	gWatchList = NULL;
}

/* report (a message box, not an error) when the write [ptr, ptr + size)
 * overlaps a watched region.  Regions inside a thread's own areas (code,
 * data, local heap) match only the thread that registered them.  `msg`
 * names the operation in the report. */
static void WatchCheckRange2(uint32_t ptr, uint32_t size, Thread_t* t, const char* msg)
{
	WatchNode_t* w;
	uint32_t last = ptr + size - 1;
	for(w = gWatchList; w; w = w->next)
		if(w->addr <= last && ptr < w->addr + w->size)
			break;
	if(!w)
		return;
	{
		uint32_t tag = ptr >> VM_TAG_SHIFT;
		if((tag == gEngine->tagCode || tag == gEngine->tagData || tag == gEngine->tagHeap) && w->threadId != Thread_GetId(t))
			return;
	}
	{
		char text[0x400], ctx[0x400];
		sprintf(text, MSG_WATCH_HIT, msg, w->name, (unsigned)w->addr, (int)w->size, (unsigned)ptr, (int)size);
		FormatErrorContext(ctx, text, t);
		MsgBox(ctx, "Assertion", OS_MB_ICONINFO | OS_MB_SYSTEMMODAL);
	}
}

// check the store of one element (size code sz, as in Opcode_Load) at ptr, then resolve the pointer
static void* WatchCheckStore(uint32_t ptr, uint32_t sz, Thread_t* t, const char* msg)
{
	static const uint32_t elemSize[3] = {1, 2, 4};
	WatchCheckRange2(ptr, elemSize[sz & 3], t, msg);
	return ResolvePtr(ptr, t);
}

// check a write of `size` bytes at ptr, then resolve the pointer
static void* WatchCheckRange(uint32_t ptr, uint32_t size, Thread_t* t, const char* msg)
{
	WatchCheckRange2(ptr, size, t, msg);
	return ResolvePtr(ptr, t);
}

// the checked variants of the eight writing instructions; same operands as the plain handlers

static int Opcode_StoreKeepWatch(Thread_t* t) // 09: ptr, v → v
{
	uint32_t v = Thread_Pop(t), ptr = Thread_Pop(t), sz = RdU8(t);
	StoreSized((uint8_t*)WatchCheckStore(ptr, sz, t, MSG_WATCH_WRITE), sz, v);
	Thread_Push(t, v);
	return 0;
}

static int Opcode_StoreWatch(Thread_t* t) // 0A: v, ptr →
{
	uint32_t ptr = Thread_Pop(t), v = Thread_Pop(t), sz = RdU8(t);
	StoreSized((uint8_t*)WatchCheckStore(ptr, sz, t, MSG_WATCH_WRITE), sz, v);
	return 0;
}

static int Opcode_StoreMultiWatch(Thread_t* t) // 0C: ptr, v[cnt] →
{
	static const uint32_t elemSize[3] = {1, 2, 4};
	uint32_t vals[0x100];
	uint32_t sz = RdU8(t), cnt = RdU8(t), i, ptr;
	for(i = 0; i < cnt; i++)
		vals[i] = Thread_Pop(t);
	ptr = Thread_Pop(t);
	for(i = cnt; i > 0; i--)
	{
		StoreSized((uint8_t*)WatchCheckStore(ptr, sz, t, MSG_WATCH_WRITE), sz, vals[i - 1]);
		ptr += elemSize[sz & 3];
	}
	return 0;
}

static int Opcode_MemcpyWatch(Thread_t* t) // 60: dst, src, n →
{
	uint32_t n = Thread_Pop(t);
	void* src = PopPtr(t);
	uint32_t dp = Thread_Pop(t);
	memcpy(WatchCheckRange(dp, n, t, MSG_WATCH_WRITE), src, n);
	return 0;
}

static int Opcode_MemclrWatch(Thread_t* t) // 61: dst, n →
{
	uint32_t n = Thread_Pop(t), dp = Thread_Pop(t);
	memset(WatchCheckRange(dp, n, t, MSG_WATCH_WRITE), 0, n);
	return 0;
}

static int Opcode_MemsetWatch(Thread_t* t) // 62: dst, n, val →
{
	uint32_t val = Thread_Pop(t), n = Thread_Pop(t), dp = Thread_Pop(t);
	memset(WatchCheckRange(dp, n, t, MSG_WATCH_WRITE), (int)(val & 0xff), n);
	return 0;
}

static int Opcode_StrcpyWatch(Thread_t* t) // 6A: dst, src →
{
	char* src = (char*)PopPtr(t);
	uint32_t dp = Thread_Pop(t);
	char* dst = (char*)WatchCheckRange(dp, (uint32_t)strlen(src) + 1, t, MSG_WATCH_WRITE);
	strcpy(dst, src);
	return 0;
}

// the check follows the write here: the length is only known once the text is formatted
static int Opcode_SprintfWatch(Thread_t* t) // 6F: args…, dst, fmt →
{
	char* fmt = (char*)PopPtr(t);
	uint32_t dp = Thread_Pop(t);
	char* dst = (char*)ResolvePtr(dp, t);
	VmSprintf(t, dst, fmt);
	WatchCheckRange2(dp, (uint32_t)strlen(dst) + 1, t, MSG_WATCH_WRITE);
	return 0;
}

// swap the eight checked handlers in and out of the main table
static void SetWatchMode(int on)
{
	if(on)
	{
		vm_optable_main[0x09] = Opcode_StoreKeepWatch;
		vm_optable_main[0x0a] = Opcode_StoreWatch;
		vm_optable_main[0x0c] = Opcode_StoreMultiWatch;
		vm_optable_main[0x60] = Opcode_MemcpyWatch;
		vm_optable_main[0x61] = Opcode_MemclrWatch;
		vm_optable_main[0x62] = Opcode_MemsetWatch;
		vm_optable_main[0x6a] = Opcode_StrcpyWatch;
		vm_optable_main[0x6f] = Opcode_SprintfWatch;
	}
	else
	{
		vm_optable_main[0x09] = Opcode_StoreKeep;
		vm_optable_main[0x0a] = Opcode_Store;
		vm_optable_main[0x0c] = Opcode_StoreMulti;
		vm_optable_main[0x60] = Opcode_Memcpy;
		vm_optable_main[0x61] = Opcode_Memclr;
		vm_optable_main[0x62] = Opcode_Memset;
		vm_optable_main[0x6a] = Opcode_Strcpy;
		vm_optable_main[0x6f] = Opcode_Sprintf;
	}
}

// turn the write checks on (non-zero) or off for every thread
static int Opcode_WatchMode(Thread_t* t) // 74: on →
{
	SetWatchMode(Thread_Pop(t) != 0);
	return 0;
}

// register a region to watch (WatchAdd); 0 when its size is 0
static int Opcode_WatchAdd(Thread_t* t) // 75: addr, size, name → ok
{
	char* name = (char*)PopPtr(t);
	uint32_t size = Thread_Pop(t), addr = Thread_Pop(t);
	Thread_Push(t, (uint32_t)WatchAdd(addr, size, name, t));
	return 0;
}

// ---- debugging message boxes -----------------------------------------------

/* a system-modal yes / no question box with the script's text; `flag`
 * selects the default button (yes when non-zero, no otherwise).  Pushes 1
 * when "yes" was chosen. */
static int Opcode_ConfirmBox(Thread_t* t) // 78: text, flag → yes
{
	uint32_t flag = Thread_Pop(t);
	char* text = (char*)PopPtr(t);
	uint32_t style = (flag ? 0 : OS_MB_DEFBUTTON2) | OS_MB_YESNO | OS_MB_ICONQUESTION | OS_MB_SYSTEMMODAL;
	int res = (MsgBoxScript(text, MSG_CONFIRM, style) == OS_IDYES) ? 1 : 0;
	static int s_op78Logs = 0;
	if(s_op78Logs < 15)
	{
		extern void OsSwitch_BootLog(const char* msg);
		char lbuf[192];
		snprintf(lbuf, sizeof(lbuf), "[Op78] s=%s flag=%d -> %d",
			text ? text : "(null)", (int)flag, res);
		OsSwitch_BootLog(lbuf);
		s_op78Logs++;
	}
	Thread_Push(t, (uint32_t)res);
	return 0;
}

// a message box with the text and the thread's context (thread number, program, position)
static int Opcode_DebugMsg(Thread_t* t) // 79: text →
{
	char* text = (char*)PopPtr(t);
	char body[0x1000], ctx[0x1000];
	sprintf(body, "Message : %s", text);
	FormatErrorContext(ctx, body, t);
	MsgBoxScript(ctx, "Display", OS_MB_ICONINFO | OS_MB_SYSTEMMODAL);
	return 0;
}

// a message box with the value in decimal and hexadecimal and the thread's context
static int Opcode_DebugNum(Thread_t* t) // 7A: v →
{
	uint32_t v = Thread_Pop(t);
	char body[0x1000], ctx[0x1000];
	sprintf(body, "Number : %d ( $%.8x )", (int)v, (unsigned)v);
	FormatErrorContext(ctx, body, t);
	MsgBoxScript(ctx, "Assertion", OS_MB_ICONINFO | OS_MB_SYSTEMMODAL);
	return 0;
}

/* a message box with a hex and ASCII dump of `size` bytes at `mem` under
 * `title`, 16 bytes per line with control bytes shown as spaces; a size
 * outside 1 .. 0x400 is a script error */
static int Opcode_DebugDump(Thread_t* t) // 7B: title, mem, size →
{
	int32_t size = (int32_t)Thread_Pop(t);
	uint8_t* mem = (uint8_t*)PopPtr(t);
	char* title = (char*)PopPtr(t);
	char dump[0x4000], line[0x100], ascii[0x100], text[0x4000];
	int off;

	if(size < 1 || size > 0x400)
	{
		char msg[0x100];
		sprintf(msg, MSG_BAD_DUMP_SIZE, (int)size);
		ScriptError(msg, t);
	}
	dump[0] = 0;
	for(off = 0; off < size; off += 16)
	{
		int n = size - off < 16 ? size - off : 16, i;
		line[0] = 0;
		for(i = 0; i < n; i++)
		{
			char tmp[0x100];
			sprintf(tmp, "%s%.2X ", line, mem[off + i]);
			strcpy(line, tmp);
		}
		memcpy(ascii, mem + off, (size_t)n);
		ascii[n] = 0;
		for(i = 0; i < n; i++)
			if((uint8_t)ascii[i] < 0x20)
				ascii[i] = ' ';
		sprintf(text, "%s\n0x%.4X : %s %s", dump, off, line, ascii);
		strcpy(dump, text);
	}
	sprintf(text, "%s\n\n%s", title, dump);
	MsgBoxScript(text, "memory dump", OS_MB_SYSTEMMODAL);
	return 0;
}

/* render a hex dump of `len` bytes at `data` into the managed bitmap `bmp`
 * at (x, y) with the given font size and colour (Vm_DebugText) */
static int Opcode_DebugText(Thread_t* t) // 7D: bmp, x, y, data, len, fontSize, colour →
{
	uint32_t colour = Thread_Pop(t), fontSize = Thread_Pop(t), len = Thread_Pop(t);
	const void* data = PopPtr(t);
	int32_t y = (int32_t)Thread_Pop(t), x = (int32_t)Thread_Pop(t);
	uint32_t bmp = Thread_Pop(t);
	Vm_DebugText(bmp, x, y, data, len, (int)fontSize, colour, t);
	return 0;
}

/* "7F" is a build-dependent debugging hook before 1.667, a no-op in most
 * builds; from 1.667 on the byte dispatches the "7F xx" family (Opcode_Sys7F) */
static int Opcode_Nop(Thread_t* t) // 7F (before 1.667): →
{
	BGI_UNUSED(t);
	return 0;
}

// ---- sub-table dispatchers --------------------------------------------------

/*
 * Fill one family's 256-entry handler table for the selected engine
 * version.  `fam` names the family in the profile's opcode sets: an opcode
 * the version does not define stays NULL, which raises the original's
 * "undefined instruction" error when a script reaches it; one it defines but
 * no registration covers gets Opcode_NotImplemented.  `list` holds the `n`
 * registrations: each carries the generations it is valid for, and when
 * several cover the opcode for this version the one with the narrowest
 * range wins, so a version-specific variant can sit next to the general
 * handler.  A per-opcode override from the profile (Engine_OpcodeOverride)
 * replaces the opcode set's answer.
 */
void Vm_FillTable(VmHandler_t* table, OpFamily_t fam, const OpEntry_t* list, size_t n)
{
	int op;
	size_t i;
	EngineGen_t gen = (gEngine->gen == GEN_1_687) ? GEN_1_670 : gEngine->gen;
	for(op = 0; op < 256; op++)
	{
		int defined = OpSet_Has(fam, op, gen);
		int ov = Engine_OpcodeOverride(fam, op);
		const OpEntry_t* best = NULL;
		if(ov >= 0)
			defined = ov;
		table[op] = NULL;
		if(!defined)
			continue;
		for(i = 0; i < n; i++)
		{
			const OpEntry_t* e = &list[i];
			if(e->op != op || gen < e->from || gen > e->to)
				continue;
			if(!best || e->to - e->from < best->to - best->from)
				best = e; // the most specific range wins
		}
		table[op] = best ? best->fn : Opcode_NotImplemented;
	}
}

/* the stand-in for an opcode the profile defines but no handler covers: a
 * script error naming the opcode bytes (two for a family instruction) and
 * the engine version */
int Opcode_NotImplemented(Thread_t* t)
{
	uint32_t ip = Thread_CurOpIP(t);
	uint8_t op = t->code[ip];
	char msg[0x100];
	if(op >= 0x7f && op != 0xff)
		sprintf(msg, "Opcode $%02X%02X of engine version %s is not implemented yet", op, t->code[ip + 1], gEngine->name);
	else
		sprintf(msg, "Opcode $%02X of engine version %s is not implemented yet", op, gEngine->name);
	ScriptError(msg, t);
	return 0;
}

/* --list-missing: print, family by family, the opcodes the profile defines
 * that still run Opcode_NotImplemented, then their total */
void Vm_ListMissing(FILE* out)
{
	static const struct
	{
		const char* name;
		VmHandler_t* table;
	} fams[] = {{"main", vm_optable_main}, {"7F", vm_optable_7F}, {"80", vm_optable_80}, {"81", vm_optable_81},
		{"90", vm_optable_90}, {"91", vm_optable_91}, {"92", vm_optable_92}, {"A0", vm_optable_A0},
		{"B0", vm_optable_B0}, {"C0", vm_optable_C0}, {"D0", vm_optable_D0}, {"E0", vm_optable_E0},
		{"EF", vm_optable_EF}};
	size_t f;
	int total = 0;
	for(f = 0; f < BGI_COUNTOF(fams); f++)
	{
		int op, n = 0;
		for(op = 0; op < 256; op++)
		{
			if(fams[f].table[op] != Opcode_NotImplemented)
				continue;
			if(n++ == 0)
				fprintf(out, "%s:", fams[f].name);
			fprintf(out, " %02X", op);
		}
		if(n)
			fprintf(out, "\n");
		total += n;
	}
	fprintf(out, "%s: %d opcodes without a handler\n", gEngine->name, total);
}

// fill every handler table for the selected engine profile; once, before the first instruction
/* 7F 88 / 7F 89 / 7F 8A: 1.686.4+ 文件枚举 (FindFirst / FindClose / FindNext) */
typedef struct {
	int used;
	OsFind_t* find;
	OsFindData_t first;
	int hasFirst;
} FindSlot7F_t;

static FindSlot7F_t g_findSlots7F[256];

static int Opcode_7F88_FindFirst(Thread_t* t)
{
	uint32_t pathTag = Thread_Pop(t);
	uint32_t outPtrTag = Thread_Pop(t);
	const char* path = (const char*)ResolvePtr(pathTag, t);
	uint32_t* outHandle = (uint32_t*)ResolvePtr(outPtrTag, t);
	if(!path || !outHandle)
	{
		Thread_Push(t, (uint32_t)-1);
		return 0;
	}
	int slot = -1;
	for(int i = 0; i < 256; i++)
	{
		if(!g_findSlots7F[i].used) { slot = i; break; }
	}
	if(slot < 0)
	{
		*outHandle = 0;
		Thread_Push(t, 4);
		return 0;
	}
	OsFindData_t ent;
	memset(&ent, 0, sizeof(ent));
	OsFind_t* f = OS_FindFirst(path, &ent);
	if(!f)
	{
		*outHandle = 0;
		Thread_Push(t, 4);
		return 0;
	}
	g_findSlots7F[slot].used = 1;
	g_findSlots7F[slot].find = f;
	g_findSlots7F[slot].first = ent;
	g_findSlots7F[slot].hasFirst = 1;
	*outHandle = (uint32_t)(slot | 0x1000);
	Thread_Push(t, 0);
	return 0;
}

static int Opcode_7F89_FindClose(Thread_t* t)
{
	uint32_t handle = Thread_Pop(t);
	int slot = (int)(handle & 0xFF);
	if((handle & ~0xFFu) != 0x1000u || !g_findSlots7F[slot].used)
	{
		Thread_Push(t, 1);
		return 0;
	}
	if(g_findSlots7F[slot].find)
		OS_FindClose(g_findSlots7F[slot].find);
	memset(&g_findSlots7F[slot], 0, sizeof(g_findSlots7F[slot]));
	Thread_Push(t, 0);
	return 0;
}

static int Opcode_7F8A_FindNext(Thread_t* t)
{
	uint32_t outNameTag = Thread_Pop(t);
	uint32_t bufSize = Thread_Pop(t);
	uint32_t handle = Thread_Pop(t);
	char* outName = (char*)ResolvePtr(outNameTag, t);
	int slot = (int)(handle & 0xFF);
	if((handle & ~0xFFu) != 0x1000u || !g_findSlots7F[slot].used || !outName || bufSize == 0)
	{
		Thread_Push(t, 1);
		return 0;
	}
	OsFindData_t ent;
	if(g_findSlots7F[slot].hasFirst)
	{
		ent = g_findSlots7F[slot].first;
		g_findSlots7F[slot].hasFirst = 0;
	}
	else
	{
		memset(&ent, 0, sizeof(ent));
		if(!OS_FindNext(g_findSlots7F[slot].find, &ent))
		{
			Thread_Push(t, 2);
			return 0;
		}
	}
	size_t n = strlen(ent.name);
	if(n >= bufSize) n = bufSize - 1;
	memcpy(outName, ent.name, n);
	outName[n] = '\0';
	Thread_Push(t, 0);
	return 0;
}

void Vm_TablesInit(void)
{
	Vm_OptableMainInit();
	Vm_Optable80Init();
	Vm_Optable90Init();
	Vm_Optable91Init();
	Vm_Optable92Init();
	Vm_OptableA0Init();
	Vm_OptableB0Init();
	Vm_OptableC0Init();
	// the families of the later builds (docs/versions.md)
	Vm_FillTable(vm_optable_7F, OPFAM_7F, NULL, 0);
	if(gEngine->gen == GEN_1_687) {
	vm_optable_7F[0x88] = Opcode_7F88_FindFirst;
	vm_optable_7F[0x89] = Opcode_7F89_FindClose;
	vm_optable_7F[0x8A] = Opcode_7F8A_FindNext;
	}
	Vm_Optable81Init();
	Vm_FillTable(vm_optable_D0, OPFAM_D0, NULL, 0);
	Vm_FillTable(vm_optable_E0, OPFAM_E0, NULL, 0);
	Vm_OptableEFInit(); // OpenBGI's own extensions
}

// the tables of the families that later builds added (docs/versions.md)
VmHandler_t vm_optable_7F[256]; // "7F xx", 1.667 on
VmHandler_t vm_optable_81[256]; // "81 xx", 1.69 build 472 on (an empty family until 1.529; ops_sys81.c)
VmHandler_t vm_optable_D0[256]; // "D0 xx", 1.535 on: the evaluation instructions
VmHandler_t vm_optable_E0[256]; // "E0 xx", 1.588 on (its own table from 1.653)
VmHandler_t vm_optable_EF[256]; // "EF xx": the OpenBGI extensions, a byte no original build uses (ops_obgi.c)

/* read the second opcode byte and dispatch through the family table; a
 * sub-opcode without a handler raises the family's "undefined instruction"
 * script error (`errFmt` takes the byte) */
static uint32_t g_subOpMs[1024];
static uint32_t g_subOpCnt[1024];

void SubOpProf_Reset(void)
{
	memset(g_subOpMs, 0, sizeof(g_subOpMs));
	memset(g_subOpCnt, 0, sizeof(g_subOpCnt));
}

void SubOpProf_Top(uint32_t* outOp, uint32_t* outMs, uint32_t* outCnt)
{
	uint32_t bestMs = 0;
	int bestIdx = -1;
	for(int i = 0; i < 1024; i++)
	{
		if(g_subOpMs[i] > bestMs)
		{
			bestMs = g_subOpMs[i];
			bestIdx = i;
		}
	}
	if(bestIdx < 0)
	{
		*outOp = 0; *outMs = 0; *outCnt = 0;
		return;
	}
	int grp = bestIdx >> 8;
	uint32_t base = (grp == 0 ? 0x8000u : (grp == 1 ? 0x9000u : (grp == 2 ? 0x9100u : 0xA000u)));
	*outOp = base | (uint32_t)(bestIdx & 0xFF);
	*outMs = g_subOpMs[bestIdx];
	*outCnt = g_subOpCnt[bestIdx];
}

int g_traceAfterClick = 0;

static int Dispatch(Thread_t* t, VmHandler_t* table, const char* errFmt)
{
	uint8_t sub = RdU8(t);
	{
		extern int g_traceAfterTitle;
		extern int g_traceAfterClick;
		static const uint8_t* s_firstCode = NULL;
		static const uint8_t* s_prevCode = NULL;
		static uint32_t s_prevIp = 0xffffffffu;
		static uint8_t s_prevFam = 0, s_prevSub = 0;
		static int s_iplCount = 0;
		static int s_mainCount = 0;
		static int s_afterCount = 0;
		static int s_clickCount = 0;
		uint32_t curIp = Thread_CurOpIP(t);
		uint8_t fam = *(const uint8_t*)ResolvePtr(curIp | VM_TAG_CODE, t);
		if(!s_firstCode)
			s_firstCode = t->code;
		int isIpl = (t->code == s_firstCode);
		int isPoll = (fam == 0x80 && (sub == 0x04 || sub == 0x17 || sub == 0x5F || sub == 0xA0));
		int isDup = (t->code == s_prevCode && curIp == s_prevIp && fam == s_prevFam && sub == s_prevSub);
		if(!isDup && !isPoll && ((isIpl && s_iplCount < 4) || (!isIpl && s_mainCount < 6) || (g_traceAfterTitle && s_afterCount < 8) || (g_traceAfterClick && s_clickCount < 25)))
		{
			extern void OsSwitch_BootLog(const char* msg);
			char lbuf[96];
			snprintf(lbuf, sizeof(lbuf), "[vm] code=%p IP=0x%04X fam=0x%02X sub=0x%02X", (const void*)t->code, curIp, fam, sub);
			OsSwitch_BootLog(lbuf);
			if(g_traceAfterClick && s_clickCount < 25) s_clickCount++;
			else if(g_traceAfterTitle) s_afterCount++;
			else if(isIpl) s_iplCount++;
			else s_mainCount++;
			s_prevCode = t->code;
			s_prevIp = curIp;
			s_prevFam = fam;
			s_prevSub = sub;
		}
		{
			extern int g_traceAfterTitle;
			static int s_bsTraceCount = 0;
			if(g_traceAfterTitle && s_bsTraceCount < 60 && fam >= 0x80 && !isPoll)
			{
				ModuleNode_t* m = t->modules;
				while(m && m->base > curIp)
					m = m->next;
				if(m && m->name && (
					strstr(m->name, "scrgrp6._bp") ||
					strstr(m->name, "scrgrp7._bp") ||
					(strstr(m->name, "scrgrp5._bp") && (unsigned)(curIp - m->base) >= 0x2800 && (unsigned)(curIp - m->base) <= 0x3100)))
				{
					extern void OsSwitch_BootLog(const char* msg);
					char lbuf[128];
					snprintf(lbuf, sizeof(lbuf), "[BSRun] mod=%s ip=0x%X op=0x%04X",
						m->name, (unsigned)(curIp - m->base), (unsigned)(((uint32_t)fam << 8) | sub));
					OsSwitch_BootLog(lbuf);
					s_bsTraceCount++;
				}
			}
		}
	}
	if(!table[sub])
	{
		char msg[0x100];
		sprintf(msg, errFmt, sub);
		ScriptError(msg, t);
	}
	uint32_t op_t0 = OS_TicksMs();
	uint32_t op16 = (table == vm_optable_80 ? 0x8000u : (table == vm_optable_90 ? 0x9000u : (table == vm_optable_91 ? 0x9100u : 0xA000u))) | (uint32_t)sub;
	{
		extern uint32_t g_lastSubOp;
		g_lastSubOp = op16;
	}
	int ret = table[sub](t);
	{
		int grp = (table == vm_optable_80 ? 0 : (table == vm_optable_90 ? 1 : (table == vm_optable_91 ? 2 : 3)));
		int idx = (grp << 8) | (int)sub;
		g_subOpMs[idx] += OS_TicksMs() - op_t0;
		g_subOpCnt[idx]++;
	}
#if 0
	{
		uint32_t op_dt = OS_TicksMs() - op_t0;
		if(op_dt > 30)
		{
			extern uint32_t g_vmFrameId;
			uint32_t op = (table == vm_optable_80 ? 0x8000u : (table == vm_optable_90 ? 0x9000u : 0xA000u)) | (uint32_t)sub;
			FILE* fp = ((FILE*)0);
			if(fp)
			{
				fprintf(fp, "[Op80] sub=0x%04x ms=%u frame=%u\n", (unsigned)op, (unsigned)op_dt, (unsigned)g_vmFrameId);
				fflush(fp);
				fclose(fp);
			}
		}
	}
#endif
#if 0
	if(table == vm_optable_80 || table == vm_optable_90)
	{
		static int s_trace169 = 0;
		if(s_trace169 < 150)
		{
			if(s_trace169 >= 25)
			{
				uint32_t op = (table == vm_optable_80 ? 0x8000u : 0x9000u) | (uint32_t)sub;
				FILE* fp = ((FILE*)0);
				if(fp)
				{
					fprintf(fp, "[Trace169] step=%d op=0x%04x ret=0x%x\n", s_trace169, (unsigned)op, (unsigned)ret);
					fflush(fp);
					fclose(fp);
					fp = NULL;
				}
			}
			s_trace169++;
		}
	}
#endif
	return ret;
}

// the dispatchers of the two-byte families; each reads the sub-opcode and runs its handler

static int Opcode_Sys(Thread_t* t) // 80: the "80 xx" system family (ops_sys.c)
{
	return Dispatch(t, vm_optable_80, MSG_UNDEF_SYS);
}

static int Opcode_Grp0(Thread_t* t) // 90: the "90 xx" graphics family (ops_gfx0.c)
{
	return Dispatch(t, vm_optable_90, MSG_UNDEF_GFX90);
}

static int Opcode_Grp1(Thread_t* t) // 91: the "91 xx" graphics family (ops_gfx1.c)
{
	return Dispatch(t, vm_optable_91, MSG_UNDEF_GFX91);
}

static int Opcode_Grp2(Thread_t* t) // 92: the "92 xx" graphics family (ops_gfx2.c)
{
	return Dispatch(t, vm_optable_92, MSG_UNDEF_GFX92);
}

static int Opcode_Snd(Thread_t* t) // A0: the "A0 xx" sound family (ops_snd.c)
{
	return Dispatch(t, vm_optable_A0, MSG_UNDEF_SND);
}

static int Opcode_Ext0(Thread_t* t) // B0: the "B0 xx" extension family (ops_ext0.c)
{
	return Dispatch(t, vm_optable_B0, MSG_UNDEF_EXTB0);
}

static int Opcode_Ext1(Thread_t* t) // C0: the "C0 xx" extension family (ops_ext1.c)
{
	return Dispatch(t, vm_optable_C0, MSG_UNDEF_EXTC0);
}

// the dispatchers of the later builds' families
static int Opcode_Sys7F(Thread_t* t) // 7F (1.667 on): the "7F xx" family
{
	return Dispatch(t, vm_optable_7F, MSG_UNDEF_SYS7F);
}

static int Opcode_Sys81(Thread_t* t) // 81 (1.69/472 on): the "81 xx" system family (ops_sys81.c)
{
	return Dispatch(t, vm_optable_81, MSG_UNDEF_SYS81);
}

static int Opcode_Eval(Thread_t* t) // D0 (1.535 on): the "D0 xx" evaluation family
{
	return Dispatch(t, vm_optable_D0, MSG_UNDEF_EVAL);
}

static int Opcode_Ext2(Thread_t* t) // E0 (1.588 on): the "E0 xx" extension family
{
	return Dispatch(t, vm_optable_E0, MSG_UNDEF_EXTE0);
}

static int Opcode_Obgi(Thread_t* t) // EF: the "EF xx" OpenBGI extension family (ops_obgi.c)
{
	return Dispatch(t, vm_optable_EF, MSG_UNDEF_OBGI);
}

int Opcode_User(Thread_t* t); // FF: the user-defined instructions "FF xx" (userop.c)

// ---- the main table -----------------------------------------------------

VmHandler_t vm_optable_main[256]; // the base instructions and the family dispatchers; SetWatchMode patches it

/* register the base instructions and the family dispatchers.  A variant for
 * later generations follows the general entry of its opcode ("6C"); the
 * dispatchers of the families that later builds added come last. */
// ---- 1.667+ compact opcodes ------------------------------------------------

static int64_t RdSleb64(Thread_t* t)
{
	uint64_t v = 0;
	int shift = 0, i;
	for(i = 0; i < 10; i++)
	{
		uint8_t b = RdU8(t);
		if(shift < 64)
			v |= (uint64_t)(b & 0x7fu) << shift;
		shift += 7;
		if(!(b & 0x80u))
		{
			if((b & 0x40u) && shift < 64)
				v |= (~0ull) << shift;
			return (int64_t)v;
		}
	}
	return (int64_t)v;
}

static int32_t RdSleb(Thread_t* t)
{
	return (int32_t)RdSleb64(t);
}

static int32_t RdSlebTag(Thread_t* t, uint32_t* szOut)
{
	int64_t v = RdSleb64(t);
	*szOut = (uint32_t)v & 3u;
	return (int32_t)(v >> 2);
}

static uint8_t* LocalPtr(Thread_t* t, uint16_t lv, uint32_t* szOut)
{
	*szOut = (uint32_t)(lv >> 14);
	return (uint8_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)(lv & 0x3fffu)) | VM_TAG_DATA, t);
}

static uint32_t ShiftSigned(uint32_t val, int8_t amt)
{
	return amt >= 0 ? (val << (amt & 31)) : (uint32_t)((int32_t)val >> ((-amt) & 31));
}

static int Opcode_StoreLocal(Thread_t* t) // 0F: v →
{
	uint16_t lv = RdU16(t);
	uint32_t sz, v = Thread_Pop(t);
	uint8_t* p = LocalPtr(t, lv, &sz);
	StoreSized(p, sz, v);
	return 0;
}

static int Opcode_AdjFp(Thread_t* t) // 12: →
{
	int32_t d = RdSleb(t);
	uint32_t fp = (uint32_t)((int32_t)Thread_GetFP(t) + d);
	if(fp >= t->dataSize)
	{
		char msg[0x100];
		sprintf(msg, MSG_SP_OUT_OF_RANGE, (unsigned)fp);
		ScriptError(msg, t);
	}
	Thread_SetFP(t, fp);
	return 0;
}

static int Opcode_LoadAbs(Thread_t* t) // 18: → v
{
	uint32_t addr = RdU32(t);
	uint32_t sz = addr >> 30;
	uint32_t off = addr & 0x00ffffffu;
	uint32_t elem = sz == 0 ? 1 : (sz == 1 ? 2 : 4);
	if(!gGlobalMem || off + elem > gGlobalMemSize)
		Thread_Push(t, 0);
	else
		Thread_Push(t, LoadSized(gGlobalMem + off, sz));
	return 0;
}

static int Opcode_PushLocal(Thread_t* t) // 19: → v
{
	uint16_t lv = RdU16(t);
	uint32_t sz;
	const uint8_t* p = LocalPtr(t, lv, &sz);
	Thread_Push(t, LoadSized(p, sz));
	return 0;
}

static int Opcode_PushLocalAdd(Thread_t* t) // 1A: → v
{
	uint16_t lv = RdU16(t);
	int32_t off = RdSleb(t);
	uint32_t sz;
	const uint8_t* p = LocalPtr(t, lv, &sz);
	Thread_Push(t, LoadSized(p, sz) + (uint32_t)off);
	return 0;
}

static int Opcode_PushLocalIndex(Thread_t* t) // 1B: base → base + local * scale
{
	uint16_t lv = RdU16(t);
	int32_t scale = RdSleb(t);
	uint32_t sz, base = Thread_Pop(t);
	const uint8_t* p = LocalPtr(t, lv, &sz);
	int32_t idx = (int32_t)LoadSized(p, sz);
	Thread_Push(t, base + (uint32_t)(idx * scale));
	return 0;
}

static int Opcode_PushLocalShl(Thread_t* t) // 1C: → local << amt
{
	uint16_t lv = RdU16(t);
	int8_t amt = (int8_t)RdU8(t);
	uint32_t sz;
	const uint8_t* p = LocalPtr(t, lv, &sz);
	Thread_Push(t, ShiftSigned(LoadSized(p, sz), amt));
	return 0;
}

static int Opcode_MulLocal(Thread_t* t) // 1D: a → a * local
{
	uint16_t lv = RdU16(t);
	uint32_t sz;
	const uint8_t* p = LocalPtr(t, lv, &sz);
	int32_t a = (int32_t)Thread_Pop(t);
	int32_t b = (int32_t)LoadSized(p, sz);
	Thread_Push(t, (uint32_t)(a * b));
	return 0;
}

static int Opcode_DivLocal(Thread_t* t) // 1E: a → a / local
{
	uint16_t lv = RdU16(t);
	uint32_t sz;
	const uint8_t* p = LocalPtr(t, lv, &sz);
	int32_t a = (int32_t)Thread_Pop(t);
	int32_t b = (int32_t)LoadSized(p, sz);
	Thread_Push(t, b == 0 ? 0xffffffffu : (uint32_t)(a / b));
	return 0;
}

static int Opcode_LoadRel(Thread_t* t) // 1F: ptr → *(ptr + (v >> 2)) [sz = v & 3]
{
	int32_t v = RdSleb(t);
	uint32_t sz = (uint32_t)v & 3u;
	int32_t off = v >> 2;
	uint32_t ptr = Thread_Pop(t);
	const uint8_t* p = (const uint8_t*)ResolvePtr(ptr + (uint32_t)off, t);
	Thread_Push(t, LoadSized(p, sz));
	return 0;
}

static int Opcode_AddImm(Thread_t* t) // 2C: a → a + imm
{
	int32_t imm = RdSleb(t);
	Thread_Push(t, Thread_Pop(t) + (uint32_t)imm);
	return 0;
}

static int Opcode_MulImm(Thread_t* t) // 2D: a → a * imm
{
	int32_t imm = RdSleb(t);
	int32_t a = (int32_t)Thread_Pop(t);
	Thread_Push(t, (uint32_t)(a * imm));
	return 0;
}

static int Opcode_MulAddImm(Thread_t* t) // 2E: base, idx → base + idx * imm
{
	int32_t imm = RdSleb(t);
	int32_t idx = (int32_t)Thread_Pop(t);
	uint32_t base = Thread_Pop(t);
	Thread_Push(t, base + (uint32_t)(idx * imm));
	return 0;
}

static int Opcode_DivImm(Thread_t* t) // 2F: a → a / imm
{
	int32_t imm = RdSleb(t);
	int32_t a = (int32_t)Thread_Pop(t);
	Thread_Push(t, imm == 0 ? 0xffffffffu : (uint32_t)(a / imm));
	return 0;
}

static int Opcode_Jcmp(Thread_t* t) // 3B: a, b →
{
	uint8_t cc = RdU8(t);
	int32_t rel = (int16_t)RdU16(t);
	int32_t b = (int32_t)Thread_Pop(t);
	int32_t a = (int32_t)Thread_Pop(t);
	int take;
	switch(cc & 0x0fu)
	{
		case 0: take = a != b; break;
		case 1: take = a == b; break;
		case 2: take = a >= b; break;
		case 3: take = a > b; break;
		case 4: take = a < b; break;
		case 5: take = a <= b; break;
		case 6: take = ((uint32_t)a & (uint32_t)b) == 0; break;
		case 7: take = ((uint32_t)a | (uint32_t)b) == 0; break;
		case 8: take = !(a && b); break;
		case 9: take = !(a || b); break;
		default: take = 0; break;
	}
	if(cc & 0x80u)
		take = !take;
	if(take)
	{
		uint32_t dst = (uint32_t)((int32_t)Thread_CurOpIP(t) + rel);
		if(dst >= t->codeSize)
		{
			char msg[0x100];
			sprintf(msg, MSG_IP_OUT_OF_RANGE, (unsigned)dst);
			ScriptError(msg, t);
		}
		Thread_SetIP(t, dst);
	}
	return 0;
}

static int Opcode_ShiftImm(Thread_t* t) // 3C: a → a << amt
{
	int8_t amt = (int8_t)RdU8(t);
	uint32_t a = Thread_Pop(t);
	Thread_Push(t, ShiftSigned(a, amt));
	return 0;
}

static int Opcode_PushMulti(Thread_t* t) // 03 (1.670+): → v[cnt]
{
	uint8_t tag = RdU8(t);
	if(tag & 0x80u)
	{
		if(!(tag & 0x7cu))
		{
			switch(tag & 3u)
			{
				case 0: Thread_Push(t, (uint32_t)(int32_t)(int8_t)RdU8(t)); break;
				case 1: Thread_Push(t, (uint32_t)(int32_t)(int16_t)RdU16(t)); break;
				case 2: Thread_Push(t, RdU32(t)); break;
				case 3:
				{
					uint32_t lo = RdU32(t);
					(void)RdU32(t);
					Thread_Push(t, lo);
					break;
				}
			}
		}
	}
	else
	{
		uint32_t i, cnt = (uint32_t)tag + 1u;
		for(i = 0; i < cnt; i++)
			Thread_Push(t, (uint32_t)RdSleb(t));
	}
	return 0;
}

static int Opcode_StoreImm(Thread_t* t) // 0D (1.670+): ptr →
{
	uint32_t sz;
	int32_t val = RdSlebTag(t, &sz);
	uint8_t* p = (uint8_t*)PopPtr(t);
	StoreSized(p, sz, (uint32_t)val);
	return 0;
}

static int Opcode_StoreLocalImm(Thread_t* t) // 0E (1.670+): →
{
	uint16_t off = RdU16(t);
	uint32_t sz;
	int32_t val = RdSlebTag(t, &sz);
	uint8_t* p = (uint8_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)off) | VM_TAG_DATA, t);
	StoreSized(p, sz, (uint32_t)val);
	return 0;
}

static int Opcode_JmpRel16(Thread_t* t) // 13 (1.670+): →
{
	int32_t rel = (int16_t)RdU16(t);
	uint32_t dst = (uint32_t)((int32_t)Thread_CurOpIP(t) + rel);
	if(dst >= t->codeSize)
	{
		char msg[0x100];
		sprintf(msg, MSG_IP_OUT_OF_RANGE, (unsigned)dst);
		ScriptError(msg, t);
	}
	Thread_SetIP(t, dst);
	return 0;
}

static int Opcode_Pop(Thread_t* t) // 73 (1.670+): v →
{
	(void)Thread_Pop(t);
	return 0;
}

static int Opcode_PushLocalMulti(Thread_t* t) // E3 (1.670+): → local[cnt]
{
	uint32_t i, cnt = (uint32_t)RdU8(t) + 1u;
	for(i = 0; i < cnt; i++)
	{
		uint16_t lv = RdU16(t);
		uint32_t sz;
		const uint8_t* p = LocalPtr(t, lv, &sz);
		Thread_Push(t, LoadSized(p, sz));
	}
	return 0;
}

static int Opcode_LoadLocalRel(Thread_t* t) // E4 (1.670+): → *(local + off)
{
	uint16_t lv = RdU16(t);
	uint32_t sz;
	int32_t off = RdSlebTag(t, &sz);
	uint32_t lsz;
	const uint8_t* lp = LocalPtr(t, lv, &lsz);
	uint32_t base = LoadSized(lp, lsz);
	const uint8_t* p = (const uint8_t*)ResolvePtr(base + (uint32_t)off, t);
	Thread_Push(t, LoadSized(p, sz));
	return 0;
}

static int Opcode_LoadLocalIdx(Thread_t* t) // E5 (1.670+): base → *(base + local * scale)
{
	uint16_t lv = RdU16(t);
	uint32_t sz;
	int32_t scale = RdSlebTag(t, &sz);
	uint32_t base = Thread_Pop(t);
	uint32_t lsz;
	const uint8_t* lp = LocalPtr(t, lv, &lsz);
	int32_t idx = (int32_t)LoadSized(lp, lsz);
	const uint8_t* p = (const uint8_t*)ResolvePtr(base + (uint32_t)(idx * scale), t);
	Thread_Push(t, LoadSized(p, sz));
	return 0;
}

static int Opcode_StoreLocalAdd(Thread_t* t) // E6 (1.670+): dst → (*dst = local + off)
{
	uint16_t lv = RdU16(t);
	uint32_t sz;
	int32_t off = RdSlebTag(t, &sz);
	uint8_t* dst = (uint8_t*)PopPtr(t);
	uint32_t lsz;
	const uint8_t* lp = LocalPtr(t, lv, &lsz);
	uint32_t val = LoadSized(lp, lsz) + (uint32_t)off;
	StoreSized(dst, sz, val);
	return 0;
}

static int Opcode_StoreLocalMulAdd(Thread_t* t) // E7 (1.670+): dst, base → (*dst = base + local * scale)
{
	uint16_t lv = RdU16(t);
	uint32_t sz;
	int32_t scale = RdSlebTag(t, &sz);
	uint32_t base = Thread_Pop(t);
	uint8_t* dst = (uint8_t*)PopPtr(t);
	uint32_t lsz;
	const uint8_t* lp = LocalPtr(t, lv, &lsz);
	int32_t idx = (int32_t)LoadSized(lp, lsz);
	StoreSized(dst, sz, base + (uint32_t)(idx * scale));
	return 0;
}

// BGI 1.687 (TriplePairing) compact local/compound opcodes
static int Opcode_LoadLocal32_1687(Thread_t* t) // D4: <u16 off> -> push local[off]
{
	uint16_t off = RdU16(t);
	uint32_t ptr = (Thread_GetFP(t) - off) | VM_TAG_DATA;
	const uint8_t* p = (const uint8_t*)ResolvePtr(ptr, t);
	Thread_Push(t, LoadSized(p, 2));
	return 0;
}

static int Opcode_AddLocal32_1687(Thread_t* t) // D5: <u16 off> <sleb v> -> push local[off] + v
{
	uint16_t off = RdU16(t);
	int32_t v = RdSleb(t);
	uint32_t ptr = (Thread_GetFP(t) - off) | VM_TAG_DATA;
	const uint8_t* p = (const uint8_t*)ResolvePtr(ptr, t);
	int32_t val = (int32_t)LoadSized(p, 2) + v;
	Thread_Push(t, (uint32_t)val);
	return 0;
}

static int EvalCmp_1687(uint8_t op, int32_t lhs, int32_t rhs)
{
	switch(op & 0x0f)
	{
	case 0: return (lhs == rhs);
	case 1: return (lhs != rhs);
	case 2: return (lhs < rhs);
	case 3: return (lhs <= rhs);
	case 4: return (lhs >= rhs);
	case 5: return (lhs > rhs);
	case 6: return (int)(lhs & rhs);
	case 7: return (int)(lhs | rhs);
	case 8: return (lhs != 0 && rhs != 0);
	case 9: return (lhs != 0 || rhs != 0);
	default: return 0;
	}
}

static int Opcode_LocalCmp_1687(Thread_t* t) // DA: <u8 mode> <u16 off> <sleb rhs> -> push cmp(local[off], rhs)
{
	uint8_t mode = RdU8(t);
	uint16_t off = RdU16(t);
	int32_t rhs = RdSleb(t);
	uint32_t ptr = (Thread_GetFP(t) - off) | VM_TAG_DATA;
	int32_t lhs = (int32_t)LoadSized((const uint8_t*)ResolvePtr(ptr, t), 2);
	Thread_Push(t, (uint32_t)EvalCmp_1687(mode, lhs, rhs));
	return 0;
}

static int Opcode_LocalCmpJmp_1687(Thread_t* t) // DC: <u8 mode> <i16 rel_jmp> <u16 off> <sleb rhs>
{
	uint8_t mode = RdU8(t);
	int16_t rel_jmp = (int16_t)RdU16(t);
	uint16_t off = RdU16(t);
	int32_t rhs = RdSleb(t);
	uint32_t ptr = (Thread_GetFP(t) - off) | VM_TAG_DATA;
	int32_t lhs = (int32_t)LoadSized((const uint8_t*)ResolvePtr(ptr, t), 2);
	int cond = EvalCmp_1687(mode, lhs, rhs);
	if((mode & 0x80) == 0)
		cond = !cond;
	if(cond)
		Thread_SetIP(t, (uint32_t)((int32_t)Thread_CurOpIP(t) + rel_jmp));
	return 0;
}

static int Opcode_StoreLocalAddU32_1687(Thread_t* t) // F0: <u32 dst_ptr> <u16 spec> <sleb v>
{
	uint32_t dstPtr = RdU32(t);
	uint16_t spec = RdU16(t);
	int32_t v = RdSleb(t);
	uint32_t lptr = (Thread_GetFP(t) - (spec & 0x3fff)) | VM_TAG_DATA;
	int32_t lval = (int32_t)LoadSized((const uint8_t*)ResolvePtr(lptr, t), 2);
	int32_t res = lval + v;
	uint8_t* dp = (uint8_t*)ResolvePtr(dstPtr, t);
	uint32_t sz = (uint32_t)(spec >> 14);
	if(sz == 2) *(uint32_t*)dp = (uint32_t)res;
	else if(sz == 1) *(uint16_t*)dp = (uint16_t)res;
	else *dp = (uint8_t)res;
	return 0;
}


static int Opcode_LocalScaleAdd_1687(Thread_t* t) // F8: <i32 imm> <u16 off> <i16 scale>
{
	int32_t imm = (int32_t)RdU32(t);
	uint16_t off = RdU16(t);
	int16_t scale = (int16_t)RdU16(t);
	uint32_t lptr = (Thread_GetFP(t) - off) | VM_TAG_DATA;
	int32_t lval = (int32_t)LoadSized((const uint8_t*)ResolvePtr(lptr, t), 2);
	Thread_Push(t, (uint32_t)(lval * (int32_t)scale + imm));
	return 0;
}

static int32_t EvalArith_1687(uint8_t op, int32_t lhs, int32_t rhs)
{
	switch(op & 0x1f)
	{
	case 0: return (int32_t)((uint32_t)lhs + (uint32_t)rhs);
	case 1: return (int32_t)((uint32_t)lhs - (uint32_t)rhs);
	case 2: return (int32_t)((uint32_t)lhs * (uint32_t)rhs);
	case 3: return rhs == 0 ? 0 : (lhs / rhs);
	case 4: return rhs == 0 ? 0 : (lhs % rhs);
	case 5: return lhs & rhs;
	case 6: return lhs | rhs;
	case 7: return lhs ^ rhs;
	case 8: return (int32_t)((uint32_t)lhs << (rhs & 31));
	case 9: return (int32_t)((uint32_t)lhs >> (rhs & 31));
	case 10: return lhs >> (rhs & 31);
	default: return 0;
	}
}

static int Opcode_LogNot_1687(Thread_t* t) // 3A: pop v -> push (v == 0)
{
	uint32_t v = Thread_Pop(t);
	Thread_Push(t, (v == 0) ? 1u : 0u);
	return 0;
}

static int Opcode_CmpJmp_1687(Thread_t* t) // 3B: <u8 mode> <i16 rel_jmp>, pop rhs, lhs
{
	uint8_t mode = RdU8(t);
	int16_t rel_jmp = (int16_t)RdU16(t);
	int32_t rhs = (int32_t)Thread_Pop(t);
	int32_t lhs = (int32_t)Thread_Pop(t);
	int cond = EvalCmp_1687(mode, lhs, rhs);
	if((mode & 0x80) == 0)
		cond = !cond;
	if(cond)
		Thread_SetIP(t, (uint32_t)((int32_t)Thread_CurOpIP(t) + rel_jmp));
	return 0;
}

static int Opcode_ShiftConst_1687(Thread_t* t) // 3C: <i8 sh>, pop v -> push (sh >= 0 ? v << sh : v >> -sh)
{
	int8_t sh = (int8_t)RdU8(t);
	int32_t v = (int32_t)Thread_Pop(t);
	uint32_t res = (sh >= 0) ? ((uint32_t)v << (sh & 31)) : (uint32_t)(v >> ((-sh) & 31));
	Thread_Push(t, res);
	return 0;
}

static int Opcode_StoreBinOp_1687(Thread_t* t) // 3E/3F: <u8 mode>, pop/sleb rhs, pop lhs, dst -> *dst = op(lhs, rhs)
{
	uint8_t curOp = *(const uint8_t*)ResolvePtr(Thread_CurOpIP(t) | VM_TAG_CODE, t);
	uint8_t mode = RdU8(t);
	int32_t rhs = (curOp == 0x3f) ? RdSleb(t) : (int32_t)Thread_Pop(t);
	int32_t lhs = (int32_t)Thread_Pop(t);
	uint8_t* dst = (uint8_t*)PopPtr(t);
	int32_t res = (mode & 0x20) ? EvalCmp_1687(mode & 0x1f, lhs, rhs) : EvalArith_1687(mode & 0x1f, lhs, rhs);
	if(!dst) return 0;
	uint8_t sz = (uint8_t)(mode >> 6);
	if(sz == 2) *(uint32_t*)dst = (uint32_t)res;
	else if(sz == 1) *(uint16_t*)dst = (uint16_t)res;
	else *dst = (uint8_t)res;
	return 0;
}

static int Opcode_LocalMulAddPop_1687(Thread_t* t) // D8: <u16 off> <sleb scale>, pop addend -> push local[off]*scale + addend
{
	uint16_t off = RdU16(t);
	int32_t scale = RdSleb(t);
	int32_t addend = (int32_t)Thread_Pop(t);
	uint32_t lptr = (Thread_GetFP(t) - off) | VM_TAG_DATA;
	int32_t lval = (int32_t)LoadSized((const uint8_t*)ResolvePtr(lptr, t), 2);
	Thread_Push(t, (uint32_t)(lval * scale + addend));
	return 0;
}

static int Opcode_SelectLocal_1687(Thread_t* t) // E8: <u16 spec>, pop v_false, v_true, cond -> local[off] = cond ? v_true : v_false
{
	uint16_t spec = RdU16(t);
	uint32_t v_false = Thread_Pop(t);
	uint32_t v_true = Thread_Pop(t);
	uint32_t cond = Thread_Pop(t);
	uint32_t val = cond ? v_true : v_false;
	uint32_t lptr = (Thread_GetFP(t) - (spec & 0x3fff)) | VM_TAG_DATA;
	uint8_t* dp = (uint8_t*)ResolvePtr(lptr, t);
	uint32_t sz = (uint32_t)(spec >> 14);
	if(sz == 2) *(uint32_t*)dp = val;
	else if(sz == 1) *(uint16_t*)dp = (uint16_t)val;
	else *dp = (uint8_t)val;
	return 0;
}

static int Opcode_StoreLocalAddLocal_1687(Thread_t* t) // F1: <u16 dst_off> <u16 src_spec> <sleb v> -> local[dst_off] = local[src] + v
{
	uint16_t dst_off = RdU16(t);
	uint16_t src_spec = RdU16(t);
	int32_t v = RdSleb(t);
	uint32_t dptr = (Thread_GetFP(t) - dst_off) | VM_TAG_DATA;
	uint32_t sptr = (Thread_GetFP(t) - (src_spec & 0x3fff)) | VM_TAG_DATA;
	int32_t res = (int32_t)LoadSized((const uint8_t*)ResolvePtr(sptr, t), 2) + v;
	uint8_t* dp = (uint8_t*)ResolvePtr(dptr, t);
	uint32_t sz = (uint32_t)(src_spec >> 14);
	if(sz == 2) *(uint32_t*)dp = (uint32_t)res;
	else if(sz == 1) *(uint16_t*)dp = (uint16_t)res;
	else *dp = (uint8_t)res;
	return 0;
}


static int Opcode_DerefLocalCmpJmp_1687(Thread_t* t) // DD: <u8 mode> <i16 rel_jmp> <u16 off> <slebTag disp> <sleb rhs>
{
	uint8_t mode = RdU8(t);
	int16_t rel_jmp = (int16_t)RdU16(t);
	uint16_t off = RdU16(t);
	uint32_t sz = 0;
	int32_t disp = RdSlebTag(t, &sz);
	int32_t rhs = RdSleb(t);
	uint32_t lptr = (Thread_GetFP(t) - off) | VM_TAG_DATA;
	uint32_t base = LoadSized((const uint8_t*)ResolvePtr(lptr, t), 2);
	const uint8_t* p = (const uint8_t*)ResolvePtr(base + (uint32_t)disp, t);
	int32_t lhs = 0;
	if(p)
	{
		if(sz == 2) lhs = (int32_t)*(const int32_t*)p;
		else if(sz == 1) lhs = (int32_t)*(const int16_t*)p;
		else lhs = (int32_t)*(const int8_t*)p;
	}
	int cond = EvalCmp_1687(mode, lhs, rhs);
	if((mode & 0x80) == 0)
		cond = !cond;
	if(cond)
		Thread_SetIP(t, (uint32_t)((int32_t)Thread_CurOpIP(t) + rel_jmp));
	return 0;
}

static int Opcode_LocalScaleAddToLocal_1687(Thread_t* t) // F9: <u16 off1> <i16 imm> <u16 off2> <i16 scale> -> push local[off1] + local[off2]*scale + imm
{
	uint16_t off1 = RdU16(t);
	int16_t imm = (int16_t)RdU16(t);
	uint16_t off2 = RdU16(t);
	int16_t scale = (int16_t)RdU16(t);
	uint32_t ptr1 = (Thread_GetFP(t) - off1) | VM_TAG_DATA;
	uint32_t ptr2 = (Thread_GetFP(t) - off2) | VM_TAG_DATA;
	int32_t v1 = (int32_t)LoadSized((const uint8_t*)ResolvePtr(ptr1, t), 2);
	int32_t v2 = (int32_t)LoadSized((const uint8_t*)ResolvePtr(ptr2, t), 2);
	Thread_Push(t, (uint32_t)(v1 + v2 * (int32_t)scale + (int32_t)imm));
	return 0;
}

static int Opcode_LocalScaleAddI32ToLocal_1687(Thread_t* t) // F4: <u16 dst> <i32 imm> <u16 src_spec> <i16 scale>
{
	uint16_t dst_off = RdU16(t);
	int32_t imm = (int32_t)RdU32(t);
	uint16_t src_spec = RdU16(t);
	int16_t scale = (int16_t)RdU16(t);
	uint32_t dptr = (Thread_GetFP(t) - dst_off) | VM_TAG_DATA;
	uint32_t sptr = (Thread_GetFP(t) - (src_spec & 0x3fff)) | VM_TAG_DATA;
	int32_t sval = (int32_t)LoadSized((const uint8_t*)ResolvePtr(sptr, t), 2);
	*(uint32_t*)ResolvePtr(dptr, t) = (uint32_t)(sval * (int32_t)scale + imm);
	return 0;
}

static int Opcode_LoadLocalArray_1687(Thread_t* t) // FB: <u16 arr_off> <u16 idx_spec> <i16 scale>
{
	uint16_t arr_off = RdU16(t);
	uint16_t idx_spec = RdU16(t);
	int16_t scale = (int16_t)RdU16(t);
	uint32_t iptr = (Thread_GetFP(t) - (idx_spec & 0x3fff)) | VM_TAG_DATA;
	int32_t idx = (int32_t)LoadSized((const uint8_t*)ResolvePtr(iptr, t), 2);
	uint32_t ptr = ((Thread_GetFP(t) - arr_off) | VM_TAG_DATA) + (uint32_t)(idx * (int32_t)scale);
	Thread_Push(t, LoadSized((const uint8_t*)ResolvePtr(ptr, t), (uint32_t)(idx_spec >> 14)));
	return 0;
}

static int Opcode_CallRel_1687(Thread_t* t) // EE: <i16 rel_off> -> call (CurOpIP + rel_off)
{
	int16_t rel = (int16_t)RdU16(t);
	uint32_t target = (uint32_t)((int32_t)Thread_CurOpIP(t) + rel);
	if(target == 0 || target == 0xffffffffu)
		return 0;
	if(Thread_GetFP(t) + 4 >= t->dataSize)
		ScriptError(MSG_STACK_FULL, t);
	FramePush(t, Thread_CurOpIP(t) + 3);
	if(target >= t->codeSize)
	{
		char msg[0x100];
		sprintf(msg, MSG_IP_OUT_OF_RANGE, (unsigned)target);
		ScriptError(msg, t);
	}
	Thread_SetIP(t, target);
	return 0;
}

static int Opcode_LocalTestJmp_1687(Thread_t* t) // DE: <i16 rel_off> <u16 spec>
{
	int16_t rel = (int16_t)RdU16(t);
	uint16_t spec = RdU16(t);
	uint32_t lptr = (Thread_GetFP(t) - (spec & 0x7fff)) | VM_TAG_DATA;
	int32_t val = (int32_t)LoadSized((const uint8_t*)ResolvePtr(lptr, t), 2);
	int cond = (spec & 0x8000) ? (val != 0) : (val == 0);
	if(cond)
		Thread_SetIP(t, (uint32_t)((int32_t)Thread_CurOpIP(t) + rel));
	return 0;
}

/* 1.687: 0x36 <u8 mode> <sleb rhs>, pop lhs -> push EvalCmp_1687(mode, lhs, rhs) */
static int Opcode_Cmp_1687(Thread_t* t)
{
	uint8_t mode = RdU8(t);
	int32_t rhs = RdSleb(t);
	int32_t lhs = (int32_t)Thread_Pop(t);
	Thread_Push(t, (uint32_t)EvalCmp_1687(mode, lhs, rhs));
	return 0;
}

/* 1.687: 0x37 <u8 mode> <i16 rel_jmp> <sleb rhs>, pop lhs -> 条件跳转 */
static int Opcode_CmpImmJmp_1687(Thread_t* t)
{
	uint8_t mode = RdU8(t);
	int16_t rel = (int16_t)RdU16(t);
	int32_t rhs = RdSleb(t);
	int32_t lhs = (int32_t)Thread_Pop(t);
	int cond = EvalCmp_1687(mode & 0x0f, lhs, rhs);
	if((mode & 0x80) == 0)
		cond = !cond;
	if(cond)
		Thread_SetIP(t, (uint32_t)((int32_t)Thread_CurOpIP(t) + rel));
	return 0;
}

/* 1.687: 0xD6 <u16 off> <slebtag disp> -> 压入 *(*(FP - off) + disp) */
static int Opcode_LoadLocalDeref_1687(Thread_t* t)
{
	uint16_t off = RdU16(t);
	uint32_t sz = 2;
	int32_t disp = RdSlebTag(t, &sz);
	uint32_t basePtr = *(const uint32_t*)ResolvePtr((Thread_GetFP(t) - off) | VM_TAG_DATA, t);
	const uint8_t* p = (const uint8_t*)ResolvePtr((uint32_t)((int32_t)basePtr + disp), t);
	Thread_Push(t, (uint32_t)LoadSized(p, sz));
	return 0;
}

/* 1.687: 0xDB <u8 mode> <u16 off> <slebtag disp> <sleb rhs> -> 比较 *(*(FP - off) + disp) 与 rhs */
static int Opcode_LocalDerefCmp_1687(Thread_t* t)
{
	uint8_t mode = RdU8(t);
	uint16_t off = RdU16(t);
	uint32_t sz = 2;
	int32_t disp = RdSlebTag(t, &sz);
	int32_t rhs = RdSleb(t);
	uint32_t basePtr = *(const uint32_t*)ResolvePtr((Thread_GetFP(t) - off) | VM_TAG_DATA, t);
	int32_t lhs = (int32_t)LoadSized((const uint8_t*)ResolvePtr((uint32_t)((int32_t)basePtr + disp), t), sz);
	Thread_Push(t, (uint32_t)EvalCmp_1687(mode, lhs, rhs));
	return 0;
}

/* 1.687: 0xE2 <u8 cnt_m1> (<u16 spec> * (cnt_m1 + 1)) -> 连续弹栈写入多个局部变量 */
static int Opcode_StoreLocalMulti_1687(Thread_t* t)
{
	uint32_t cnt = (uint32_t)RdU8(t) + 1u;
	uint32_t fp = Thread_GetFP(t);
	uint32_t i;
	for(i = 0; i < cnt; i++)
	{
		uint16_t spec = RdU16(t);
		uint32_t lptr = (fp - (uint32_t)(spec & 0x3fffu)) | VM_TAG_DATA;
		uint8_t* dp = (uint8_t*)ResolvePtr(lptr, t);
		uint32_t val = Thread_Pop(t);
		uint32_t sz = (uint32_t)(spec >> 14);
		if(sz == 2) *(uint32_t*)dp = val;
		else if(sz == 1) *(uint16_t*)dp = (uint16_t)val;
		else *dp = (uint8_t)val;
	}
	return 0;
}

/* 1.687: 0xEA <u16 spec> <u16 disp> <sleb val> -> *(*(FP - (spec & 0x3fff)) + disp) = val */
static int Opcode_StoreLocalDerefImm_1687(Thread_t* t)
{
	uint16_t spec = RdU16(t);
	uint16_t disp = RdU16(t);
	int32_t val = RdSleb(t);
	uint32_t basePtr = *(const uint32_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)(spec & 0x3fffu)) | VM_TAG_DATA, t);
	uint8_t* dp = (uint8_t*)ResolvePtr(basePtr + disp, t);
	uint32_t sz = (uint32_t)(spec >> 14);
	if(sz == 2) *(uint32_t*)dp = (uint32_t)val;
	else if(sz == 1) *(uint16_t*)dp = (uint16_t)val;
	else *dp = (uint8_t)val;
	return 0;
}

/* 1.687: 0xF2 <u16 off1> <u16 disp1> <u16 spec2> <sleb imm> -> *(*(FP - off1) + disp1) = *(FP - (spec2 & 0x3fff)) + imm */
static int Opcode_StoreLocalDerefAddLocal_1687(Thread_t* t)
{
	uint16_t off1 = RdU16(t);
	uint16_t disp1 = RdU16(t);
	uint16_t spec2 = RdU16(t);
	int32_t imm = RdSleb(t);
	uint32_t basePtr = *(const uint32_t*)ResolvePtr((Thread_GetFP(t) - off1) | VM_TAG_DATA, t);
	uint8_t* dp = (uint8_t*)ResolvePtr(basePtr + disp1, t);
	int32_t src = *(const int32_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)(spec2 & 0x3fffu)) | VM_TAG_DATA, t);
	int32_t res = src + imm;
	uint32_t sz = (uint32_t)(spec2 >> 14);
	if(sz == 2) *(uint32_t*)dp = (uint32_t)res;
	else if(sz == 1) *(uint16_t*)dp = (uint16_t)res;
	else *dp = (uint8_t)res;
	return 0;
}


/* 1.687: 0xF5 <u16 off_dst> <u16 off_base> <i16 imm> <u16 spec_idx> <i16 scale> */
static int Opcode_LocalScaleAddToDeref_1687(Thread_t* t)
{
	uint16_t offDst = RdU16(t);
	uint16_t offBase = RdU16(t);
	int16_t imm = (int16_t)RdU16(t);
	uint16_t specIdx = RdU16(t);
	int16_t scale = (int16_t)RdU16(t);
	uint8_t* dp = (uint8_t*)ResolvePtr((Thread_GetFP(t) - offDst) | VM_TAG_DATA, t);
	int32_t baseVal = *(const int32_t*)ResolvePtr((Thread_GetFP(t) - offBase) | VM_TAG_DATA, t);
	int32_t idxVal = *(const int32_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)(specIdx & 0x3fffu)) | VM_TAG_DATA, t);
	int32_t res = idxVal * (int32_t)scale + (int32_t)imm + baseVal;
	uint32_t sz = (uint32_t)(specIdx >> 14);
	if(sz == 2) *(uint32_t*)dp = (uint32_t)res;
	else if(sz == 1) *(uint16_t*)dp = (uint16_t)res;
	else *dp = (uint8_t)res;
	return 0;
}

static void WriteSized_1687(uint8_t* dp, uint32_t sz, int32_t val)
{
	if(sz == 2) *(uint32_t*)dp = (uint32_t)val;
	else if(sz == 1) *(uint16_t*)dp = (uint16_t)val;
	else *dp = (uint8_t)val;
}

/* 1.687: 0xD7 <u16 off> <u16 disp> <slebtag val> -> *(*(FP - off) + disp) = val */
static int Opcode_StoreLocalDerefTag_1687(Thread_t* t)
{
	uint16_t off = RdU16(t);
	uint16_t disp = RdU16(t);
	uint32_t sz = 2;
	int32_t val = RdSlebTag(t, &sz);
	uint32_t basePtr = *(const uint32_t*)ResolvePtr((Thread_GetFP(t) - off) | VM_TAG_DATA, t);
	WriteSized_1687((uint8_t*)ResolvePtr(basePtr + disp, t), sz, val);
	return 0;
}

/* 1.687: 0xDF <i16 rel> <u16 spec> <slebtag disp> -> 按 *(*(FP - (spec & 0x7fff)) + disp) 零/非零条件跳转 */
static int Opcode_LocalDerefTestJmp_1687(Thread_t* t)
{
	int16_t rel = (int16_t)RdU16(t);
	uint16_t spec = RdU16(t);
	uint32_t sz = 2;
	int32_t disp = RdSlebTag(t, &sz);
	uint32_t basePtr = *(const uint32_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)(spec & 0x7fffu)) | VM_TAG_DATA, t);
	int32_t val = (int32_t)LoadSized((const uint8_t*)ResolvePtr((uint32_t)((int32_t)basePtr + disp), t), sz);
	int cond = (spec & 0x8000u) ? (val != 0) : (val == 0);
	if(cond)
		Thread_SetIP(t, (uint32_t)((int32_t)Thread_CurOpIP(t) + rel));
	return 0;
}

/* 1.687: 0xE9 <u16 spec> <u16 disp>, pop val -> *(*(FP - (spec & 0x3fff)) + disp) = val */
static int Opcode_StoreLocalDerefPop_1687(Thread_t* t)
{
	uint16_t spec = RdU16(t);
	uint16_t disp = RdU16(t);
	int32_t val = (int32_t)Thread_Pop(t);
	uint32_t basePtr = *(const uint32_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)(spec & 0x3fffu)) | VM_TAG_DATA, t);
	WriteSized_1687((uint8_t*)ResolvePtr(basePtr + disp, t), (uint32_t)(spec >> 14), val);
	return 0;
}

/* 1.687: 0xEC <sleb len>, pop src, dst -> memcpy(dst, src, len) */
static int Opcode_Memcpy_1687(Thread_t* t)
{
	int32_t len = RdSleb(t);
	const void* src = PopPtr(t);
	void* dst = PopPtr(t);
	if(len > 0 && dst && src)
		memcpy(dst, src, (size_t)len);
	return 0;
}

/* 1.687: 0xED <u16 off> <sleb len>, pop dst -> memcpy(dst, FP - off, len) */
static int Opcode_MemcpyLocal_1687(Thread_t* t)
{
	uint16_t off = RdU16(t);
	int32_t len = RdSleb(t);
	void* dst = PopPtr(t);
	const void* src = ResolvePtr((Thread_GetFP(t) - off) | VM_TAG_DATA, t);
	if(len > 0 && dst && src)
		memcpy(dst, src, (size_t)len);
	return 0;
}

/* 1.687: 0xF7 <u16 spec> <u16 disp> <i16 scale>, pop base -> push (*(*(FP - (spec & 0x3fff)) + disp) * scale + base) */
static int Opcode_LocalDerefScaleAdd_1687(Thread_t* t)
{
	uint16_t spec = RdU16(t);
	uint16_t disp = RdU16(t);
	int16_t scale = (int16_t)RdU16(t);
	int32_t base = (int32_t)Thread_Pop(t);
	uint32_t basePtr = *(const uint32_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)(spec & 0x3fffu)) | VM_TAG_DATA, t);
	int32_t val = (int32_t)LoadSized((const uint8_t*)ResolvePtr(basePtr + disp, t), (uint32_t)(spec >> 14));
	Thread_Push(t, (uint32_t)(val * (int32_t)scale + base));
	return 0;
}

/* 1.687: 0xFA <i32 imm> <u16 spec> <i16 scale> -> push *( *(FP - (spec & 0x3fff)) * scale + imm ) */
static int Opcode_LoadGlobalScale_1687(Thread_t* t)
{
	int32_t imm = (int32_t)RdU32(t);
	uint16_t spec = RdU16(t);
	int16_t scale = (int16_t)RdU16(t);
	int32_t idx = *(const int32_t*)ResolvePtr((Thread_GetFP(t) - (uint32_t)(spec & 0x3fffu)) | VM_TAG_DATA, t);
	const uint8_t* p = (const uint8_t*)ResolvePtr((uint32_t)(idx * (int32_t)scale + imm), t);
	Thread_Push(t, (uint32_t)LoadSized(p, (uint32_t)(spec >> 14)));
	return 0;
}

/* 1.687: 0x44 -> 3D 向量模长 (int32)(sqrt(x^2 + y^2 + z^2)) */
static int Opcode_Vec3Len_1687(Thread_t* t)
{
	int32_t z = (int32_t)Thread_Pop(t);
	int32_t y = (int32_t)Thread_Pop(t);
	int32_t x = (int32_t)Thread_Pop(t);
	double d = sqrt((double)x * (double)x + (double)y * (double)y + (double)z * (double)z);
	Thread_Push(t, (uint32_t)(int32_t)d);
	return 0;
}

/* 1.687: 0x45 -> 3D 欧拉角旋转 (dstPtr, srcPtr, rx, ry, rz) */
static int Opcode_Vec3Rotate_1687(Thread_t* t)
{
	int32_t rz = (int32_t)Thread_Pop(t);
	int32_t ry = (int32_t)Thread_Pop(t);
	int32_t rx = (int32_t)Thread_Pop(t);
	const int32_t* src = (const int32_t*)PopPtr(t);
	int32_t* dst = (int32_t*)PopPtr(t);
	const double deg2rad = 3.14159265358979323846 / (180.0 * 65536.0);
	double x = (double)src[0], y = (double)src[1], z = (double)src[2];
	double sx = sin((double)rx * deg2rad), cx = cos((double)rx * deg2rad);
	double sy = sin((double)ry * deg2rad), cy = cos((double)ry * deg2rad);
	double sz = sin((double)rz * deg2rad), cz = cos((double)rz * deg2rad);
	double y1 = y * cx - z * sx, z1 = y * sx + z * cx;
	double x2 = x * cy + z1 * sy, z2 = -x * sy + z1 * cy;
	double x3 = x2 * cz - y1 * sz, y3 = x2 * sz + y1 * cz;
	dst[0] = (int32_t)llround(x3);
	dst[1] = (int32_t)llround(y3);
	dst[2] = (int32_t)llround(z2);
	return 0;
}

/* 1.687: 0x46 -> 线性插值 Lerp(a, b, num, den) */
static int Opcode_LerpRatio_1687(Thread_t* t)
{
	int32_t den = (int32_t)Thread_Pop(t);
	int32_t num = (int32_t)Thread_Pop(t);
	int32_t b = (int32_t)Thread_Pop(t);
	int32_t a = (int32_t)Thread_Pop(t);
	double frac = (den != 0) ? ((double)num / (double)den) : 0.0;
	if(frac < 0.0) frac = 0.0;
	if(frac > 1.0) frac = 1.0;
	Thread_Push(t, (uint32_t)(int32_t)llround((double)a + ((double)b - (double)a) * frac));
	return 0;
}

/* 1.687: 0x47 -> Q16.16 线性插值 Lerp(a, b, t_q16) */
static int Opcode_LerpQ16_1687(Thread_t* t)
{
	int32_t tq = (int32_t)Thread_Pop(t);
	int32_t b = (int32_t)Thread_Pop(t);
	int32_t a = (int32_t)Thread_Pop(t);
	double frac = (double)tq / 65536.0;
	if(frac < 0.0) frac = 0.0;
	if(frac > 1.0) frac = 1.0;
	Thread_Push(t, (uint32_t)(int32_t)llround((double)a + ((double)b - (double)a) * frac));
	return 0;
}

/* 1.687: 0x55 -> Q16.16 幂运算 pow(x, y) */
static int Opcode_PowQ16_1687(Thread_t* t)
{
	int32_t y = (int32_t)Thread_Pop(t);
	int32_t x = (int32_t)Thread_Pop(t);
	double res = pow((double)x / 65536.0, (double)y / 65536.0) * 65536.0;
	Thread_Push(t, (uint32_t)(int32_t)llround(res));
	return 0;
}

/* 1.687: 0x56 -> Q16.16 定点乘法 (a * b) >> 16 */
static int Opcode_MulQ16_1687(Thread_t* t)
{
	int64_t b = (int32_t)Thread_Pop(t);
	int64_t a = (int32_t)Thread_Pop(t);
	Thread_Push(t, (uint32_t)(int32_t)((a * b) >> 16));
	return 0;
}

/* 1.687: 0x57 -> Q16.16 定点除法 (a << 16) / b */
static int Opcode_DivQ16_1687(Thread_t* t)
{
	int32_t b = (int32_t)Thread_Pop(t);
	int32_t a = (int32_t)Thread_Pop(t);
	int32_t res = (b != 0) ? (int32_t)llround(((double)a / (double)b) * 65536.0) : 0;
	Thread_Push(t, (uint32_t)res);
	return 0;
}

/* 1.687: 0x58/0x59/0x5A/0x5B -> 4D int32/Q16 向量二元运算 (dst, a, b) */
static int Opcode_Vec4BinOp_1687(Thread_t* t)
{
	uint8_t op = *(const uint8_t*)ResolvePtr(Thread_CurOpIP(t) | VM_TAG_CODE, t);
	const int32_t* b = (const int32_t*)PopPtr(t);
	const int32_t* a = (const int32_t*)PopPtr(t);
	int32_t* dst = (int32_t*)PopPtr(t);
	int i;
	for(i = 0; i < 4; i++)
	{
		if(op == 0x58) dst[i] = a[i] + b[i];
		else if(op == 0x59) dst[i] = a[i] - b[i];
		else if(op == 0x5A) dst[i] = (int32_t)(((int64_t)a[i] * (int64_t)b[i]) >> 16);
		else dst[i] = (b[i] != 0) ? (int32_t)llround(((double)a[i] / (double)b[i]) * 65536.0) : 0;
	}
	return 0;
}

/* 1.687: 0x5D -> 4D 向量归一化 */
static int Opcode_Vec4Norm_1687(Thread_t* t)
{
	const int32_t* src = (const int32_t*)PopPtr(t);
	int32_t* dst = (int32_t*)PopPtr(t);
	double lenSq = 0.0;
	int i;
	for(i = 0; i < 4; i++)
	{
		double v = (double)src[i] / 65536.0;
		lenSq += v * v;
	}
	if(lenSq > 0.0)
	{
		double inv = 65536.0 / sqrt(lenSq);
		for(i = 0; i < 4; i++)
			dst[i] = (int32_t)llround(((double)src[i] / 65536.0) * inv);
	}
	else
	{
		for(i = 0; i < 4; i++)
			dst[i] = 0;
	}
	return 0;
}

/* 1.687: 0x5E/0x5F -> 4D 向量标量 Q16 乘/除 */
static int Opcode_Vec4Scale_1687(Thread_t* t)
{
	uint8_t op = *(const uint8_t*)ResolvePtr(Thread_CurOpIP(t) | VM_TAG_CODE, t);
	int32_t s = (int32_t)Thread_Pop(t);
	const int32_t* src = (const int32_t*)PopPtr(t);
	int32_t* dst = (int32_t*)PopPtr(t);
	int i;
	for(i = 0; i < 4; i++)
	{
		if(op == 0x5E) dst[i] = (int32_t)(((int64_t)src[i] * (int64_t)s) >> 16);
		else dst[i] = (s != 0) ? (int32_t)llround(((double)src[i] / (double)s) * 65536.0) : 0;
	}
	return 0;
}

/* 1.687: 0x65 -> 结构体数组 memcmp 查找 (arrayPtr, stride, count, keyPtr) -> index 或 -1 */
static int Opcode_ArrayFind_1687(Thread_t* t)
{
	const uint8_t* key = (const uint8_t*)PopPtr(t);
	uint32_t count = Thread_Pop(t);
	uint32_t stride = Thread_Pop(t);
	const uint8_t* arr = (const uint8_t*)PopPtr(t);
	uint32_t i;
	int32_t found = -1;
	for(i = 0; i < count; i++)
	{
		if(memcmp(arr + (size_t)i * stride, key, stride) == 0)
		{
			found = (int32_t)i;
			break;
		}
	}
	Thread_Push(t, (uint32_t)found);
	return 0;
}

/* 1.687: 0x77 -> 查询内部系统度量 kind -> int32 (未知返回 -1) */
static int Opcode_SysMetric_1687(Thread_t* t)
{
	int32_t kind = (int32_t)Thread_Pop(t);
	int32_t ret = -1;
	static int s_op77Logs = 0;
	if(s_op77Logs < 5)
	{
		extern void OsSwitch_BootLog(const char* msg);
		char lbuf[128];
		snprintf(lbuf, sizeof(lbuf), "[Op77] ip=0x%X kind=%d -> %d",
			(unsigned)Thread_CurOpIP(t), (int)kind, (int)ret);
		OsSwitch_BootLog(lbuf);
		s_op77Logs++;
	}
	Thread_Push(t, (uint32_t)ret);
	return 0;
}

/* 1.687: 0x7C -> 脚本正则/文本搜索占位 (outBuf, pattern) -> 0 */
static int Opcode_TextSearch_1687(Thread_t* t)
{
	const char* pat = (const char*)PopPtr(t);
	void* outBuf = PopPtr(t);
	int32_t ret = 0;
	static int s_op7cLogs = 0;
	if(s_op7cLogs < 5)
	{
		extern void OsSwitch_BootLog(const char* msg);
		char lbuf[160];
		snprintf(lbuf, sizeof(lbuf), "[Op7C] ip=0x%X out=%p pat=%s -> %d",
			(unsigned)Thread_CurOpIP(t), outBuf, pat ? pat : "(null)", (int)ret);
		OsSwitch_BootLog(lbuf);
		s_op7cLogs++;
	}
	Thread_Push(t, (uint32_t)ret);
	return 0;
}

/* 1.687: 0xEF <u32 spec> -> 间接 Call: 从 *(spec & 0x3fffffff) 读取目标代码地址（宽度 spec >> 30），
 * 非零则 FramePush(CurOpIP + 5) 并跳转至 target */
static int Opcode_CallPtr_1687(Thread_t* t)
{
	uint32_t spec = RdU32(t);
	uint32_t addr = spec & 0x3fffffffu;
	uint32_t sz = spec >> 30;
	const uint8_t* p = (const uint8_t*)ResolvePtr(addr, t);
	uint32_t target = (uint32_t)LoadSized(p, sz);
	if(target == 0)
		return 0;
	if(target >= t->codeSize)
	{
		char msg[0x100];
		sprintf(msg, MSG_IP_OUT_OF_RANGE, (unsigned)target);
		ScriptError(msg, t);
	}
	if(Thread_GetFP(t) + 4 >= t->dataSize)
		ScriptError(MSG_STACK_FULL, t);
	FramePush(t, Thread_CurOpIP(t) + 5);
	Thread_SetIP(t, target);
	return 0;
}

static int Opcode_Stub_1687(Thread_t* t)
{
	extern void OsSwitch_BootLog(const char* msg);
	char buf[160];
	uint32_t ip = Thread_CurOpIP(t);
	uint8_t op = *(const uint8_t*)ResolvePtr(ip | VM_TAG_CODE, t);
	snprintf(buf, sizeof(buf), "[VmError] Unimplemented 1.687 opcode=0x%02X at IP=0x%08X", op, ip);
	OsSwitch_BootLog(buf);
	ScriptError(buf, t);
	return 1;
}

static int Opcode_JmpCond_1687(Thread_t* t) // 15 for 1.687
{
	uint8_t mode = RdU8(t);
	uint32_t target = (mode & 8) ? (uint32_t)((int32_t)Thread_CurOpIP(t) + (int16_t)RdU16(t)) : Thread_Pop(t);
	int32_t v = (int32_t)Thread_Pop(t);
	int cond = 0;
	switch(mode & 7)
	{
	case 0: cond = (v != 0); break;
	case 1: cond = (v == 0); break;
	case 2: cond = (v < 0); break;
	case 3: cond = (v <= 0); break;
	case 4: cond = (v > 0); break;
	case 5: cond = (v >= 0); break;
	}
	if(cond)
		Thread_SetIP(t, target);
	return 0;
}

void Vm_OptableMainInit(void)
{
	static const OpEntry_t ops[] = {
		{0x00, Opcode_PushI8, GEN_FIRST, GEN_LAST},
		{0x01, Opcode_PushI16, GEN_FIRST, GEN_LAST},
		{0x02, Opcode_PushI32, GEN_FIRST, GEN_LAST},
		{0x03, Opcode_PushMulti, GEN_1_670, GEN_LAST},
		{0x04, Opcode_PushLocalAddr, GEN_FIRST, GEN_LAST},
		{0x05, Opcode_PushCodeAddr, GEN_FIRST, GEN_LAST},
		{0x06, Opcode_PushCodeOff, GEN_FIRST, GEN_LAST},
		{0x08, Opcode_Load, GEN_FIRST, GEN_LAST},
		{0x09, Opcode_StoreKeep, GEN_FIRST, GEN_LAST},
		{0x0a, Opcode_Store, GEN_FIRST, GEN_LAST},
		{0x0b, Opcode_StoreInline, GEN_FIRST, GEN_LAST},
		{0x0c, Opcode_StoreMulti, GEN_FIRST, GEN_LAST},
		{0x0d, Opcode_StoreImm, GEN_1_670, GEN_LAST},
		{0x0e, Opcode_StoreLocalImm, GEN_1_670, GEN_LAST},
		{0x0f, Opcode_StoreLocal, GEN_1_667, GEN_LAST},
		{0x10, Opcode_PushFp, GEN_FIRST, GEN_LAST},
		{0x11, Opcode_SetFp, GEN_FIRST, GEN_LAST},
		{0x12, Opcode_AdjFp, GEN_1_667, GEN_LAST},
		{0x13, Opcode_JmpRel16, GEN_1_670, GEN_LAST},
		{0x14, Opcode_Jmp, GEN_FIRST, GEN_LAST},
		{0x15, Opcode_Jcc, GEN_FIRST, GEN_LAST},
		{0x16, Opcode_Call, GEN_FIRST, GEN_LAST},
		{0x17, Opcode_Ret, GEN_FIRST, GEN_LAST},
		{0x18, Opcode_LoadAbs, GEN_1_667, GEN_LAST},
		{0x19, Opcode_PushLocal, GEN_1_667, GEN_LAST},
		{0x1a, Opcode_PushLocalAdd, GEN_1_667, GEN_LAST},
		{0x1b, Opcode_PushLocalIndex, GEN_1_667, GEN_LAST},
		{0x1c, Opcode_PushLocalShl, GEN_1_667, GEN_LAST},
		{0x1d, Opcode_MulLocal, GEN_1_667, GEN_LAST},
		{0x1e, Opcode_DivLocal, GEN_1_667, GEN_LAST},
		{0x1f, Opcode_LoadRel, GEN_1_667, GEN_LAST},
		{0x20, Opcode_Add, GEN_FIRST, GEN_LAST},
		{0x21, Opcode_Sub, GEN_FIRST, GEN_LAST},
		{0x22, Opcode_Mul, GEN_FIRST, GEN_LAST},
		{0x23, Opcode_Div, GEN_FIRST, GEN_LAST},
		{0x24, Opcode_Mod, GEN_FIRST, GEN_LAST},
		{0x25, Opcode_And, GEN_FIRST, GEN_LAST},
		{0x26, Opcode_Or, GEN_FIRST, GEN_LAST},
		{0x27, Opcode_Xor, GEN_FIRST, GEN_LAST},
		{0x28, Opcode_Not, GEN_FIRST, GEN_LAST},
		{0x29, Opcode_Shl, GEN_FIRST, GEN_LAST},
		{0x2a, Opcode_Shr, GEN_FIRST, GEN_LAST},
		{0x2b, Opcode_Sar, GEN_FIRST, GEN_LAST},
		{0x2c, Opcode_AddImm, GEN_1_667, GEN_LAST},
		{0x2d, Opcode_MulImm, GEN_1_667, GEN_LAST},
		{0x2e, Opcode_MulAddImm, GEN_1_667, GEN_LAST},
		{0x2f, Opcode_DivImm, GEN_1_667, GEN_LAST},
		{0x30, Opcode_Eq, GEN_FIRST, GEN_LAST},
		{0x31, Opcode_Ne, GEN_FIRST, GEN_LAST},
		{0x32, Opcode_Le, GEN_FIRST, GEN_LAST},
		{0x33, Opcode_Ge, GEN_FIRST, GEN_LAST},
		{0x34, Opcode_Lt, GEN_FIRST, GEN_LAST},
		{0x35, Opcode_Gt, GEN_FIRST, GEN_LAST},
		{0x38, Opcode_Land, GEN_FIRST, GEN_LAST},
		{0x39, Opcode_Lor, GEN_FIRST, GEN_LAST},
		{0x3a, Opcode_Lnot, GEN_FIRST, GEN_LAST},
		{0x3b, Opcode_Jcmp, GEN_1_667, GEN_LAST},
		{0x3c, Opcode_ShiftImm, GEN_1_667, GEN_LAST},
		{0x40, Opcode_Select, GEN_FIRST, GEN_LAST},
		{0x42, Opcode_Muldiv, GEN_FIRST, GEN_LAST},
		{0x43, Opcode_Atan2, GEN_1_69_472, GEN_LAST},
		{0x44, Opcode_Vec3Len_1687, GEN_1_669, GEN_LAST},
		{0x48, Opcode_Sin, GEN_FIRST, GEN_LAST},
		{0x49, Opcode_Cos, GEN_FIRST, GEN_LAST},
		{0x50, Opcode_Add64, GEN_1_69_472, GEN_LAST},
		{0x51, Opcode_Sub64, GEN_1_69_472, GEN_LAST},
		{0x52, Opcode_Mul64, GEN_1_69_472, GEN_LAST},
		{0x53, Opcode_Div64, GEN_1_69_472, GEN_LAST},
		{0x54, Opcode_Mod64, GEN_1_69_472, GEN_LAST},
		{0x60, Opcode_Memcpy, GEN_FIRST, GEN_LAST},
		{0x61, Opcode_Memclr, GEN_FIRST, GEN_LAST},
		{0x62, Opcode_Memset, GEN_FIRST, GEN_LAST},
		{0x63, Opcode_Memcmp, GEN_FIRST, GEN_LAST},
		{0x64, Opcode_ArrayFill, GEN_FIRST, GEN_LAST},
		{0x65, Opcode_ArrayFind_1687, GEN_1_667, GEN_LAST},
		{0x66, Opcode_Strstr, GEN_1_529, GEN_LAST},
		{0x67, Opcode_Strreplace, GEN_FIRST, GEN_LAST},
		{0x68, Opcode_Strlen, GEN_FIRST, GEN_LAST},
		{0x69, Opcode_Streq, GEN_FIRST, GEN_LAST},
		{0x6a, Opcode_Strcpy, GEN_FIRST, GEN_LAST},
		{0x6b, Opcode_Strcat2, GEN_FIRST, GEN_LAST},
		{0x6c, Opcode_Getchar, GEN_FIRST, GEN_LAST},
		{0x6c, Opcode_Getchar_653, GEN_1_653, GEN_LAST},
		{0x6d, Opcode_Strlwr, GEN_FIRST, GEN_LAST},
		{0x6e, Opcode_Strquote, GEN_FIRST, GEN_LAST},
		{0x6f, Opcode_Sprintf, GEN_FIRST, GEN_LAST},
		{0x70, Opcode_Lalloc, GEN_FIRST, GEN_LAST},
		{0x71, Opcode_Lfree, GEN_FIRST, GEN_LAST},
		{0x73, Opcode_Pop, GEN_1_670, GEN_LAST},
		{0x74, Opcode_WatchMode, GEN_FIRST, GEN_LAST},
		{0x75, Opcode_WatchAdd, GEN_FIRST, GEN_LAST},
		{0x78, Opcode_ConfirmBox, GEN_FIRST, GEN_LAST},
		{0x79, Opcode_DebugMsg, GEN_FIRST, GEN_LAST},
		{0x7a, Opcode_DebugNum, GEN_FIRST, GEN_LAST},
		{0x7b, Opcode_DebugDump, GEN_FIRST, GEN_LAST},
		{0x7d, Opcode_DebugText, GEN_FIRST, GEN_LAST},
		{0x7e, Opcode_ClipboardSet, GEN_1_69_472, GEN_LAST},
		{0x7f, Opcode_Nop, GEN_FIRST, GEN_1_662}, // a build-dependent debugging hook before 1.667
		{0x80, Opcode_Sys, GEN_FIRST, GEN_LAST},
		{0x90, Opcode_Grp0, GEN_FIRST, GEN_LAST},
		{0x91, Opcode_Grp1, GEN_FIRST, GEN_LAST},
		{0x92, Opcode_Grp2, GEN_FIRST, GEN_LAST},
		{0xa0, Opcode_Snd, GEN_FIRST, GEN_LAST},
		{0xb0, Opcode_Ext0, GEN_FIRST, GEN_LAST},
		{0xc0, Opcode_Ext1, GEN_FIRST, GEN_LAST},
		{0xff, Opcode_User, GEN_FIRST, GEN_LAST},
		{0x7f, Opcode_Sys7F, GEN_1_667, GEN_LAST},
		{0x81, Opcode_Sys81, GEN_1_69_451, GEN_LAST},
		{0xd0, Opcode_Eval, GEN_1_535, GEN_LAST},
		{0xe0, Opcode_Ext2, GEN_1_588, GEN_LAST},
		{0xe3, Opcode_PushLocalMulti, GEN_1_670, GEN_LAST},
		{0xe4, Opcode_LoadLocalRel, GEN_1_670, GEN_LAST},
		{0xe5, Opcode_LoadLocalIdx, GEN_1_670, GEN_LAST},
		{0xe6, Opcode_StoreLocalAdd, GEN_1_670, GEN_LAST},
		{0xe7, Opcode_StoreLocalMulAdd, GEN_1_670, GEN_LAST},
		{0xef, Opcode_Obgi, GEN_FIRST, GEN_LAST},
	};
	Vm_FillTable(vm_optable_main, OPFAM_MAIN, ops, BGI_COUNTOF(ops));
	if(gEngine->gen == GEN_1_687)
	{
		vm_optable_main[0x15] = Opcode_JmpCond_1687;
		vm_optable_main[0x3a] = Opcode_LogNot_1687;
		vm_optable_main[0x3b] = Opcode_CmpJmp_1687;
		vm_optable_main[0x3c] = Opcode_ShiftConst_1687;
		vm_optable_main[0x3e] = Opcode_StoreBinOp_1687;
		vm_optable_main[0x3f] = Opcode_StoreBinOp_1687;
		vm_optable_main[0xd4] = Opcode_LoadLocal32_1687;
		vm_optable_main[0xd5] = Opcode_AddLocal32_1687;
		vm_optable_main[0xd8] = Opcode_LocalMulAddPop_1687;
		vm_optable_main[0xda] = Opcode_LocalCmp_1687;
		vm_optable_main[0xdc] = Opcode_LocalCmpJmp_1687;
		vm_optable_main[0xdd] = Opcode_DerefLocalCmpJmp_1687;
		vm_optable_main[0xde] = Opcode_LocalTestJmp_1687;
		vm_optable_main[0xe8] = Opcode_SelectLocal_1687;
		vm_optable_main[0xee] = Opcode_CallRel_1687;
		vm_optable_main[0xef] = Opcode_CallPtr_1687;
		vm_optable_main[0xf0] = Opcode_StoreLocalAddU32_1687;
		vm_optable_main[0xf1] = Opcode_StoreLocalAddLocal_1687;
		vm_optable_main[0xf4] = Opcode_LocalScaleAddI32ToLocal_1687;
		vm_optable_main[0xf8] = Opcode_LocalScaleAdd_1687;
		vm_optable_main[0xf9] = Opcode_LocalScaleAddToLocal_1687;
		vm_optable_main[0xfb] = Opcode_LoadLocalArray_1687;
		vm_optable_main[0x36] = Opcode_Cmp_1687;
		vm_optable_main[0x37] = Opcode_CmpImmJmp_1687;
		vm_optable_main[0xd6] = Opcode_LoadLocalDeref_1687;
		vm_optable_main[0xdb] = Opcode_LocalDerefCmp_1687;
		vm_optable_main[0xe2] = Opcode_StoreLocalMulti_1687;
		vm_optable_main[0xea] = Opcode_StoreLocalDerefImm_1687;
		vm_optable_main[0xf2] = Opcode_StoreLocalDerefAddLocal_1687;
		vm_optable_main[0xf5] = Opcode_LocalScaleAddToDeref_1687;
		vm_optable_main[0x44] = Opcode_Vec3Len_1687;
		vm_optable_main[0x45] = Opcode_Vec3Rotate_1687;
		vm_optable_main[0x46] = Opcode_LerpRatio_1687;
		vm_optable_main[0x47] = Opcode_LerpQ16_1687;
		vm_optable_main[0x55] = Opcode_PowQ16_1687;
		vm_optable_main[0x56] = Opcode_MulQ16_1687;
		vm_optable_main[0x57] = Opcode_DivQ16_1687;
		vm_optable_main[0x58] = Opcode_Vec4BinOp_1687;
		vm_optable_main[0x59] = Opcode_Vec4BinOp_1687;
		vm_optable_main[0x5a] = Opcode_Vec4BinOp_1687;
		vm_optable_main[0x5b] = Opcode_Vec4BinOp_1687;
		vm_optable_main[0x5d] = Opcode_Vec4Norm_1687;
		vm_optable_main[0x5e] = Opcode_Vec4Scale_1687;
		vm_optable_main[0x5f] = Opcode_Vec4Scale_1687;
		vm_optable_main[0x65] = Opcode_ArrayFind_1687;
		vm_optable_main[0x77] = Opcode_SysMetric_1687;
		vm_optable_main[0x7c] = Opcode_TextSearch_1687;
		vm_optable_main[0xd7] = Opcode_StoreLocalDerefTag_1687;
		vm_optable_main[0xdf] = Opcode_LocalDerefTestJmp_1687;
		vm_optable_main[0xe9] = Opcode_StoreLocalDerefPop_1687;
		vm_optable_main[0xec] = Opcode_Memcpy_1687;
		vm_optable_main[0xed] = Opcode_MemcpyLocal_1687;
		vm_optable_main[0xf7] = Opcode_LocalDerefScaleAdd_1687;
		vm_optable_main[0xfa] = Opcode_LoadGlobalScale_1687;
	}
	{
		static const uint8_t stubs1687[] = {
			0xd6, 0xd7, 0xd8, 0xdd, 0xde, 0xdf, 0xe2, 0xe8, 0xe9, 0xea,
			0xec, 0xed, 0xee, 0xf0, 0xf1, 0xf2, 0xf4, 0xf5, 0xf7, 0xf8,
			0xf9, 0xfa, 0xfb, 0xff,
			0x0f, 0x1b, 0x1c, 0x1d, 0x1e, 0x37, 0x3a, 0x3b, 0x3c, 0x3e,
			0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x5d, 0x5e,
			0x5f, 0x7d, 0x7e
		};
		size_t si;
		for(si = 0; si < BGI_COUNTOF(stubs1687); si++)
		{
			if(!vm_optable_main[stubs1687[si]])
				vm_optable_main[stubs1687[si]] = Opcode_Stub_1687;
		}
	}
}
