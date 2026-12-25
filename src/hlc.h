/*
 * Copyright (C)2005-2016 Haxe Foundation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#ifndef HLC_H
#define HLC_H

#include <math.h>
#define HL_DISABLE_LEGACY_FFI
#include <hl.h>

#ifdef HLC_BOOT

// undefine some commonly used names that can clash with class/var name
#undef stdin
#undef stdout
#undef stderr
#undef EOF
#undef TRUE
#undef FALSE
#undef __SIGN
#undef INT_MAX
#undef INT_MIN
#undef INT16_MAX
#undef BIG_ENDIAN
#undef LITTLE_ENDIAN
#undef OVERFLOW
#undef UNDERFLOW
#undef DOMAIN
#undef __valid

// disable some warnings triggered by HLC code generator

#ifdef HL_VCC
#	pragma warning(disable:4100) // unreferenced param
#	pragma warning(disable:4101) // unreferenced local var
#	pragma warning(disable:4102) // unreferenced label
#	pragma warning(disable:4204) // nonstandard extension
#	pragma warning(disable:4221) // nonstandard extension
#	pragma warning(disable:4244) // possible loss of data
#	pragma warning(disable:4700) // uninitialized local variable used
#	pragma warning(disable:4701) // potentially uninitialized local variable
#	pragma warning(disable:4702) // unreachable code
#	pragma warning(disable:4703) // potentially uninitialized local
#	pragma warning(disable:4715) // control paths must return a value
#	pragma warning(disable:4716) // must return a value (ends with throw)
#	pragma warning(disable:4723) // potential divide by 0
#else
#	pragma GCC diagnostic ignored "-Wunused-variable"
#	pragma GCC diagnostic ignored "-Wunused-function"
#	pragma GCC diagnostic ignored "-Wcomment" // comment in comment
#	ifdef HL_CLANG
#	pragma GCC diagnostic ignored "-Wreturn-type"
#	pragma GCC diagnostic ignored "-Wsometimes-uninitialized"
#	else
#	pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#	pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#	endif
#endif

#endif

extern void *hlc_static_call(void *fun, hl_type *t, void **args, vdynamic *out);
extern void *hlc_get_wrapper(hl_type *t);
extern void hl_entry_point();

// allocations that don't outlive the function making them

#define HL_STACK_VIRTUAL_SIZE(nfields)	(sizeof(vvirtual) / sizeof(void*) + (nfields) * (1 + 8 / sizeof(void*)) + 1)

static inline void *hl_stack_obj( void *ptr, int size, hl_type *t ) {
	if( !t->obj->rt || !t->obj->rt->methods ) hl_get_obj_proto(t);
	memset(ptr, 0, size);
	if( t->kind == HOBJ ) *(hl_type**)ptr = t;
	return ptr;
}

static inline vvirtual *hl_stack_virtual( void *ptr, hl_type *t ) {
	vvirtual *v = (vvirtual*)ptr;
	int i;
	memset(v, 0, sizeof(vvirtual) + sizeof(void*) * t->virt->nfields + t->virt->dataSize);
	v->t = t;
	for(i=0;i<t->virt->nfields;i++)
		hl_vfields(v)[i] = (char*)v + t->virt->indexes[i];
	return v;
}

static inline void hl_stack_enum( void *ptr, int size, hl_type *t, int index ) {
	memset(ptr, 0, size);
	((venum*)ptr)->t = t;
	((venum*)ptr)->index = index;
}

static inline vclosure *hl_stack_closure( vclosure *c, hl_type *fullt, void *fvalue, void *v ) {
	memset(c, 0, sizeof(vclosure));
	c->t = hl_get_closure_type(fullt);
	c->fun = fvalue;
	c->hasValue = 1;
	c->value = v;
	return c;
}

#define HL__ENUM_CONSTRUCT__	hl_type *t; int index;
#define HL__ENUM_INDEX__(v)		((venum*)(v))->index

// write a pointer / copy a struct into GC memory
#define HL__SET_PTR(addr,v)		do { hl_gc_write_barrier(&(addr)); addr = v; } while( 0 )
#define HL__SET_STRUCT(addr,v)	do { hl_gc_write_barrier_range(&(addr),sizeof(addr) / HL_WSIZE); addr = v; } while( 0 )

#if defined(HL_VCC)
#define __hl_prefetch_m0(addr) _mm_prefetch((char*)addr, _MM_HINT_T0)
#define __hl_prefetch_m1(addr) _mm_prefetch((char*)addr, _MM_HINT_T1)
#define __hl_prefetch_m2(addr) _mm_prefetch((char*)addr, _MM_HINT_T2)
#define __hl_prefetch_m3(addr) _mm_prefetch((char*)addr, _MM_HINT_NTA)
#ifdef _MM_HINT_ET1
#define __hl_prefetch_m4(addr) _mm_prefetch((char*)addr, _MM_HINT_ET1)
#else
#define __hl_prefetch_m4(addr) _m_prefetchw((char*)addr)
#endif
#elif defined(HL_CLANG) || defined (HL_GCC)
#define __hl_prefetch_m0(addr) __builtin_prefetch((void*)addr, 0, 3)
#define __hl_prefetch_m1(addr) __builtin_prefetch((void*)addr, 0, 2)
#define __hl_prefetch_m2(addr) __builtin_prefetch((void*)addr, 0, 1)
#define __hl_prefetch_m3(addr) __builtin_prefetch((void*)addr, 0, 0)
#define __hl_prefetch_m4(addr) __builtin_prefetch((void*)addr, 1)
#elif
#define __hl_prefetch_m0(addr)
#define __hl_prefetch_m1(addr)
#define __hl_prefetch_m2(addr)
#define __hl_prefetch_m3(addr)
#define __hl_prefetch_m4(addr)
#endif

#endif
