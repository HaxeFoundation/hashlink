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
#include <hl.h>
#include "hlsystem.h"

#include <stdarg.h>
#include <string.h>

#ifdef HL_CONSOLE
#include <posix/posix.h>
#endif

#if defined(CATCH_STACK_OVERFLOW) && defined(_M_X64)
#	define RESTORE_STACK_GUARD
#	include <malloc.h>
#endif

HL_PRIM void *hl_fatal_error( const char *msg, const char *file, int line ) {
	hl_blocking(true);
#	ifdef HL_WIN_DESKTOP
    HWND consoleWnd = GetConsoleWindow();
    DWORD pid;
    GetWindowThreadProcessId(consoleWnd, &pid);
    if( consoleWnd == NULL || GetActiveWindow() != NULL || GetCurrentProcessId() == pid ) {
		char buf[256];
		sprintf(buf,"%s\n\n%s(%d)",msg,file,line);
		MessageBoxA(NULL,buf,"Fatal Error", MB_OK | MB_ICONERROR);
	}
#	endif
	printf("%s(%d) : FATAL ERROR : %s\n",file,line,msg);
	hl_blocking(false);
	hl_debug_break();
	exit(1);
	return NULL;
}

HL_PRIM uchar *hl_resolve_symbol( void *addr, uchar *out, int *outSize ) {
	return hl_setup.resolve_symbol(addr, out, outSize);
}

HL_PRIM void hl_set_error_handler( vclosure *d ) {
	hl_thread_info *t = hl_get_thread();
	t->trap_uncaught = t->trap_current;
	t->exc_handler = d;
}

static void capture_break_context( hl_thread_info *t ) {
	t->break_rip = NULL;
	if( hl_setup.capture_break_context )
		hl_setup.capture_break_context(&t->break_rip,t->break_regs);
}

static bool trap_catches( vdynamic *tcheck, vdynamic *v, vdynamic *vvalue ) {
	hl_type *ot = ((hl_type**)tcheck)[1]; // it's an obj with first field is a hl_type
	if( !ot || ot->kind == HDYN || hl_safe_cast(v->t,ot) ) return true;
	return vvalue != NULL && hl_safe_cast(vvalue->t,ot);
}

static bool break_on_trap( hl_thread_info *t, hl_trap_ctx *trap, vdynamic *v ) {
	bool unwrapped = false;
	vdynamic *vvalue = NULL;
	if( !hl_setup.is_debugger_attached ) return false;
	while( true ) {
		if( trap == NULL || trap == t->trap_uncaught || t->trap_current == NULL || trap->prev == NULL ) return true;
		if( !trap->tcheck || !v ) return false;
		if( !unwrapped ) {
			unwrapped = true;
			hl_type *vt = v->t;
			if( vt->kind == HOBJ && ucmp(vt->obj->name, USTR("haxe.ValueException")) == 0 ) {
				hl_field_lookup *f = hl_lookup_find(vt->obj->rt->lookup, vt->obj->rt->nlookup, hl_hash_gen(USTR("value"), true));
				if( f != NULL && f->field_index >= 0 )
					vvalue = *(vdynamic**)((char*)(v) + f->field_index);
			}
		}
		if( trap_catches(trap->tcheck,v,vvalue) ) return false;
		for(void **c=trap->tchecks;c && *c;c++) {
			vdynamic *g = *(vdynamic**)*c;
			if( !g || trap_catches(g,v,vvalue) ) return false;
		}
		trap = trap->prev;
	}
	return false;
}

#ifdef RESTORE_STACK_GUARD
#define STACK_GUARD_MARGIN (64 << 10)
HL_THREAD_STATIC_VAR _JUMP_BUFFER *overflow_jump;
HL_THREAD_STATIC_VAR unsigned __int64 overflow_rip;

static void overflow_landing() {
	_JUMP_BUFFER *jb = overflow_jump;
	ULONG_PTR low, high;
	GetCurrentThreadStackLimits(&low, &high);
	if( (ULONG_PTR)&low - low >= STACK_GUARD_MARGIN && _resetstkoflw() )
		hl_get_thread()->flags &= ~HL_EXC_STACK_OVERFLOW;
	jb->Rip = overflow_rip;
	jb->Rsp += 8;
	jb->Frame = 0; // already unwound : only restore the registers
	hl_longjmp((_JBTYPE*)jb, 1);
}
#endif

HL_PRIM void hl_throw( vdynamic *v ) {
	hl_thread_info *t = hl_get_thread();
	hl_trap_ctx *trap = t->trap_current;
	bool call_handler = false;
	if( t->flags & HL_EXC_KILL )
		hl_fatal("Exception Occurred");
	if( !(t->flags & HL_EXC_RETHROW) )
		t->exc_stack_count = hl_setup.capture_stack(t->exc_stack_trace, HL_EXC_MAX_STACK);
	t->exc_value = v;
	t->trap_current = trap->prev;
	call_handler = trap == t->trap_uncaught || t->trap_current == NULL;
	if( (t->flags&HL_EXC_CATCH_ALL) || break_on_trap(t,trap,v) ) {
		t->flags |= HL_EXC_IS_THROW;
		capture_break_context(t);
		hl_debug_break();
		t->break_rip = NULL;
		t->flags &= ~HL_EXC_IS_THROW;
	}
	if( trap == t->trap_uncaught ) t->trap_uncaught = NULL;
	t->flags &= ~HL_EXC_RETHROW;
	if( t->exc_handler && call_handler ) hl_dyn_call_safe(t->exc_handler,&v,1,&call_handler);
	if( hl_setup.throw_jump == NULL ) hl_setup.throw_jump = hl_longjmp;
#	ifdef RESTORE_STACK_GUARD
	if( t->flags & HL_EXC_STACK_OVERFLOW ) {
		_JUMP_BUFFER *jb = (_JUMP_BUFFER*)trap->buf;
		overflow_jump = jb;
		overflow_rip = jb->Rip;
		jb->Rip = (unsigned __int64)overflow_landing;
		jb->Rsp -= 8; // enter overflow_landing as if called, with an aligned stack
	}
#	endif
	hl_setup.throw_jump(trap->buf,1);
	HL_UNREACHABLE;
}

HL_PRIM void hl_null_access() {
	hl_error("Null access");
	HL_UNREACHABLE;
}

HL_PRIM void hl_throw_buffer( hl_buffer *b ) {
	vdynamic *d = hl_alloc_dynamic(&hlt_bytes);
	d->v.ptr = hl_buffer_content(b,NULL);
	hl_throw(d);
}

HL_PRIM void hl_dump_stack() {
	void *stack[0x1000];
	int count = hl_setup.capture_stack(stack, 0x1000);
	int i;
	for(i=0;i<count;i++) {
		void *addr = stack[i];
		uchar sym[512];
		int size = 512;
		uchar *str = hl_setup.resolve_symbol(addr, sym, &size);
		if( str == NULL ) {
			int iaddr = (int)(int_val)addr;
			usprintf(sym,512,USTR("@0x%X"),iaddr);
			str = sym;
		}
		uprintf(USTR("%s\n"),str);
	}
	fflush(stdout);
}

static bool maybe_print_custom_stack( vdynamic *exc ) {
	hl_type *ot = exc->t;
	while( ot->kind == HOBJ ) {
		if( ot->obj->super == NULL ) {
			if( ucmp(ot->obj->name, USTR("haxe.Exception")) == 0 ) {
				hl_field_lookup *f = hl_lookup_find(ot->obj->rt->lookup, ot->obj->rt->nlookup, hl_hash_gen(USTR("__customStack"), true));
				if( f == NULL || f->field_index < 0 ) break;
				vdynamic *customStack = *(vdynamic**)((char*)(exc) + f->field_index);
				if( customStack != NULL ) {
					uprintf(USTR("%s\n"), hl_to_string(customStack));
					return true;
				}
			}
			break;
		}
		ot = ot->obj->super;
	}
	return false;
}

HL_PRIM void hl_print_uncaught_exception(vdynamic *exc) {
	uprintf(USTR("Uncaught exception: %s\n"), hl_to_string(exc));
	if (!maybe_print_custom_stack(exc)) {
		varray *a = hl_exception_stack();
		for (int i = 0; i < a->size; i++)
			uprintf(USTR("Called from %s\n"), hl_aptr(a, uchar *)[i]);
	}
	fflush(stdout);
}

HL_PRIM varray *hl_exception_stack() {
	hl_thread_info *t = hl_get_thread();
	varray *a = hl_alloc_array(&hlt_bytes, t->exc_stack_count);
	int i, pos = 0;
	for(i=0;i<t->exc_stack_count;i++) {
		void *addr = t->exc_stack_trace[i];
		uchar sym[512];
		int size = 512;
		uchar *str = hl_setup.resolve_symbol(addr, sym, &size);
		if( str == NULL ) continue;
		hl_aptr(a,vbyte*)[pos++] = hl_copy_bytes((vbyte*)str,sizeof(uchar)*(size+1));
	}
	a->size = pos;
	return a;
}

HL_PRIM int hl_exception_stack_raw( varray *arr ) {
	hl_thread_info *t = hl_get_thread();
	if( arr ) memcpy(hl_aptr(arr,void*), t->exc_stack_trace, t->exc_stack_count*sizeof(void*));
	return t->exc_stack_count;
}

HL_PRIM int hl_call_stack_raw( varray *arr ) {
	if( !arr )
		return hl_setup.capture_stack(NULL,0);
	return hl_setup.capture_stack(hl_aptr(arr,void*), arr->size);
}

HL_PRIM void hl_rethrow( vdynamic *v ) {
	hl_get_thread()->flags |= HL_EXC_RETHROW;
	hl_throw(v);
}

HL_PRIM vdynamic *hl_alloc_strbytes( const uchar *fmt, ... ) {
	uchar _buf[256];
	vdynamic *d;
	int len;
	uchar *buf = _buf;
	int bsize = sizeof(_buf) / sizeof(uchar);
	va_list args;
	while( true ) {
		va_start(args, fmt);
		len = uvszprintf(buf,bsize,fmt,args);
		va_end(args);
		if( (len + 2) << 1 < bsize ) break;
		if( buf != _buf ) free(buf);
		bsize <<= 1;
		buf = (uchar*)malloc(bsize * sizeof(uchar));
	}
	d = hl_alloc_dynamic(&hlt_bytes);
	d->v.ptr = hl_copy_bytes((vbyte*)buf,(len + 1) << 1);
	if( buf != _buf ) free(buf);
	return d;
}

HL_PRIM void hl_fatal_fmt( const char *file, int line, const char *fmt, ...) {
	char buf[256];
	va_list args;
	va_start(args, fmt);
	vsprintf(buf,fmt, args);
	va_end(args);
	hl_fatal_error(buf,file,line);
}

#ifdef HL_VCC
#	pragma optimize( "", off )
#endif
HL_PRIM HL_NO_OPT void hl_breakpoint() {
	hl_thread_info *t = hl_get_thread();
	capture_break_context(t);
	hl_debug_break();
	t->break_rip = NULL;
}
#ifdef HL_VCC
#	pragma optimize( "", on )
#endif

#ifdef HL_LINUX
#include <unistd.h>
#include <fcntl.h>
#endif

#if defined(HL_MAC) && defined(__x86_64__)
	extern bool is_debugger_attached(void);
#	define MAC_DEBUG
#endif

HL_PRIM bool hl_detect_debugger() {
#	if defined(HL_WIN)
	return (bool)IsDebuggerPresent();
#	elif defined(HL_LINUX)
	static int debugger_present = -1;
	if(debugger_present < 0) {
		char buf[2048];
		char *tracer_pid;
		ssize_t num_read;
		debugger_present = 0;
		int status_fd = open("/proc/self/status", O_RDONLY);
		if (status_fd == -1)
			return 0;
		num_read = read(status_fd, buf, sizeof(buf));
		close(status_fd);
		if (num_read > 0) {
			buf[num_read] = 0;
			tracer_pid = strstr(buf, "TracerPid:");
			if (tracer_pid && atoi(tracer_pid + sizeof("TracerPid:") - 1) > 0)
				debugger_present = 1;
		}
	}
	return debugger_present == 1;
#	elif defined(MAC_DEBUG)
	return is_debugger_attached();
#	else
	return false;
#	endif
}

#ifdef HL_VCC
#	pragma optimize( "", off )
#endif
HL_PRIM HL_NO_OPT void hl_assert() {
	hl_thread_info *t = hl_get_thread();
	capture_break_context(t);
	hl_debug_break();
	t->break_rip = NULL;
	hl_error("assert");
}
#ifdef HL_VCC
#	pragma optimize( "", on )
#endif

#define _SYMBOL _ABSTRACT(hl_symbol)

DEFINE_PRIM(_ARR,exception_stack,_NO_ARG);
DEFINE_PRIM(_I32,exception_stack_raw,_ARR);
DEFINE_PRIM(_I32,call_stack_raw,_ARR);
DEFINE_PRIM(_VOID,set_error_handler,_FUN(_VOID,_DYN));
DEFINE_PRIM(_VOID,breakpoint,_NO_ARG);
DEFINE_PRIM(_BYTES,resolve_symbol, _SYMBOL _BYTES _REF(_I32));
