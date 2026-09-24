/*
 * Copyright (C)2015-2016 Haxe Foundation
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
#include <jit.h>
#include "data_struct.h"

static jit_ctx *current_ctx = NULL;

int hl_jit_trampoline = -1;
int hl_jit_null_rets[2] = { -1, -1 };
int hl_jit_stub_regs = 0;

static hl_alloc callback_alloc = {0};
static ptr_set callback_natives = {0};

void hl_jit_tag_callback( void *native ) {
	ptr_set_add_impl(&callback_alloc,&callback_natives,native);
}

bool hl_jit_is_callback( void *native ) {
	return ptr_set_exists(callback_natives,native);
}

void hl_jit_error( const char *msg, const char *func, int line ) {
	printf("*** JIT ERROR %s:%d (%s)****\n", func, line, msg);
	if( current_ctx  ) {
		jit_ctx *ctx = current_ctx;
		current_ctx = NULL;
		hl_emit_dump(ctx);
	}
	fflush(stdout);
}

void hl_jit_null_field_access( int fhash ) {
	vbyte *field = hl_field_name(fhash);
	hl_buffer *b = hl_alloc_buffer();
	hl_buffer_str(b, USTR("Null access ."));
	hl_buffer_str(b, (uchar*)field);
	vdynamic *d = hl_alloc_dynamic(&hlt_bytes);
	d->v.ptr = hl_buffer_content(b,NULL);
	hl_throw(d);
}

void hl_jit_assert() {
	vdynamic *d = hl_alloc_dynamic(&hlt_bytes);
	d->v.ptr = USTR("Assert");
	hl_throw(d);
}

void hl_emit_alloc( jit_ctx *jit );
void hl_emit_free( jit_ctx *jit );
void hl_emit_function( jit_ctx *jit );
void hl_emit_final( jit_ctx *jit );

void hl_regs_alloc( jit_ctx *jit );
void hl_regs_free( jit_ctx *jit );
void hl_regs_function( jit_ctx *jit );

void hl_codegen_alloc( jit_ctx *jit );
void hl_codegen_init( jit_ctx *jit );
void hl_codegen_free( jit_ctx *jit );
void hl_codegen_flush_consts( jit_ctx *jit );
void hl_codegen_function( jit_ctx *jit );
void hl_codegen_final( jit_ctx *jit );

void hl_jit_init_regs( regs_config *cfg );

jit_ctx *hl_jit_alloc() {
	jit_ctx *ctx = (jit_ctx*)malloc(sizeof(jit_ctx));
	memset(ctx,0,sizeof(jit_ctx));
	hl_jit_init_regs(&ctx->cfg);
	hl_alloc_init(&ctx->falloc);
	hl_emit_alloc(ctx);
	hl_regs_alloc(ctx);
	hl_codegen_alloc(ctx);
	return ctx;
}

void hl_jit_define_function( jit_ctx *ctx, int start, int size ) {
#ifdef WIN64_UNWIND_TABLES
	int fid = ctx->fdef_index++;
	if( fid >= ctx->mod->unwind_table_size ) jit_assert();
	ctx->mod->unwind_table[fid].BeginAddress = start;
	ctx->mod->unwind_table[fid].EndAddress = start + size;
#endif
}

static bool jit_code_reserve( jit_ctx *ctx, int size ) {
	int pos = ctx->out_pos;
	if( pos + size > ctx->out_max ) {
		int nsize = ctx->out_max ? ctx->out_max * 3 : 4096;
		while( pos + ctx->code_size > nsize ) nsize *= 3;
		unsigned char *nout = malloc(nsize);
		if( !nout ) return false;
		memcpy(nout,ctx->output,pos);
		free(ctx->output);
		ctx->output = nout;
		ctx->out_max = nsize;
	}
	return true;
}

static bool jit_code_append( jit_ctx *ctx ) {
	if( !jit_code_reserve(ctx,ctx->code_size) )
		return false;
	int pos = ctx->out_pos;
	memcpy(ctx->output + pos, ctx->code_instrs, ctx->code_size);
	ctx->out_pos += ctx->code_size;
	return true;
}

void hl_jit_init( jit_ctx *ctx, hl_module *m ) {
	ctx->mod = m;
	hl_jit_tag_callback(hl_dyn_call);
	hl_jit_tag_callback(hl_dyn_call_obj);
#ifdef WIN64_UNWIND_TABLES
	unsigned char version = 1;
	unsigned char flags = 0;
	unsigned char CountOfCodes = 2;
	unsigned char SizeOfProlog = 4;
	unsigned char FrameRegister = 5; // RBP
	unsigned char FrameOffset = 0;
	jit_code_reserve(ctx,64);
#	define B(v)	ctx->output[ctx->out_pos++] = v
#	define UW(offs,code,inf)	B(offs); B((code) | (inf) << 4)
	B((version) | (flags) << 3);
	B(SizeOfProlog);
	B(CountOfCodes);
	B((FrameRegister) | (FrameOffset) << 4);
	UW(4, 3 /*UWOP_SET_FPREG*/, 0);
	UW(1, 0 /*UWOP_PUSH_NONVOL*/, 5);
	while( ctx->out_pos & 15 ) B(0);
#endif
	hl_codegen_init(ctx);
	jit_code_append(ctx);
	if( m->code->hasdebug ) {
		m->jit_debug = (hl_debug_infos*)malloc(sizeof(hl_debug_infos) * m->code->nfunctions);
		memset(m->jit_debug, 0, sizeof(hl_debug_infos) * m->code->nfunctions);
	}
}

void hl_jit_free( jit_ctx *ctx, h_bool can_reset ) {
	hl_codegen_free(ctx);
	hl_regs_free(ctx);
	hl_emit_free(ctx);
	hl_free(&ctx->falloc);
	free(ctx);
}

void hl_jit_reset( jit_ctx *ctx, hl_module *m ) {
}

int hl_jit_function( jit_ctx *ctx, hl_module *m, hl_function *f ) {
	hl_free(&ctx->falloc);
	ctx->mod = m;
	ctx->fun = f;
	ctx->reg_instr_count = 0;
	ctx->code_size = 0;
	current_ctx = ctx;
	hl_emit_function(ctx);
	hl_regs_function(ctx);
	hl_codegen_function(ctx);
	int pos = ctx->out_pos;
	hl_jit_define_function(ctx, pos, ctx->code_size);
	if( m->jit_debug && ctx->code_pos_map ) {
		bool compact = ctx->code_size < 0xFFFF;
		void *debug = malloc((compact ? sizeof(unsigned short) : sizeof(int)) * (f->nops + 1));
		for(int i=0;i<=f->nops;i++) {
			int ipos = ctx->emit_pos_map[i];
			int rpos = ctx->reg_pos_map[ipos];
			int cpos = ctx->code_pos_map[rpos];
			if( compact )
				((unsigned short*)debug)[i] = (unsigned short)cpos;
			else
				((int*)debug)[i] = cpos;
		}
		int fid = (int)(f - m->code->functions);
		hl_debug_infos *dbg = &m->jit_debug[fid];
		dbg->start = pos;
		dbg->offsets = debug;
		dbg->large = !compact;
		dbg->vars_size = ctx->regs_track_count * sizeof(int);
		dbg->vars = malloc(dbg->vars_size);
		for(int i=0;i<ctx->regs_track_count>>2;i++) {
			if( ctx->regs_track[i<<2] < 0 ) continue; // saved register, not a code range
			ctx->regs_track[(i<<2)|1] = ctx->code_pos_map[ctx->regs_track[(i<<2)|1] + 1];
			ctx->regs_track[(i<<2)|2] = ctx->code_pos_map[ctx->regs_track[(i<<2)|2]];
		}
		memcpy(dbg->vars,ctx->regs_track,dbg->vars_size);
	}
	if( !jit_code_append(ctx) )
		return -1;
	current_ctx = NULL;
	return pos;
}

static void *call_jit_c2hl = hl_jit_assert;
static void *call_jit_hl2c = hl_jit_assert;
static int arg_reg_count = 0;
static int arg_fp_count = 0;
static int min_native_stack_args_size = 0;

// size and alignment of a stack argument
static int stack_arg_size( hl_type *t ) {
	if( !min_native_stack_args_size ) return HL_WSIZE;
	int size = hl_type_size(t);
	return size < min_native_stack_args_size ? min_native_stack_args_size : size;
}

static int get_next_reg( hl_type *t, int *rp, int *fp ) {
	if( t->kind == HF32 || t->kind == HF64 ) {
		if( *fp < arg_fp_count ) {
			int r = (*fp)++;
			if( IS_WINCALL64 ) (*rp)++;
			return r;
		}
		return -1;
	}
	if( *rp < arg_reg_count ) {
		int r = (*rp)++;
		if( IS_WINCALL64 ) (*fp)++;
		return r;
	}
	return -1;
}

static void *default_wrapper( hl_type *ft ) {
	return call_jit_hl2c;
}

static void *callback_c2hl( void *f, hl_type *t, void **args, vdynamic *ret ) {
	int nargs = t->fun->nargs;
	if( nargs > MAX_ARGS )
		hl_error("Too many arguments for dynamic call");
	struct {
		void *regs[MAX_ARGS];
		void *stack[MAX_ARGS];
	} vargs;
	int rp = 0, fp = 0, spos = 0;
	for(int i=0;i<t->fun->nargs;i++) {
		hl_type *at = t->fun->args[i];
		void *v = args[i];
		int r = get_next_reg(at,&rp,&fp);
		int_val iv;
		switch( at->kind ) {
		case HBOOL:
		case HUI8:
		case HUI16:
		case HI32:
		case HF32:
			iv = *(int*)v;
			break;
		case HI64:
		case HGUID:
		case HF64:
			iv = *(int_val*)v;
			break;
		default:
			iv = (int_val)v;
			break;
		}
		if( r >= 0 )
			vargs.regs[r + (at->kind == HF32 || at->kind == HF64 ? arg_reg_count : 0)] = (void*)iv;
		else {
			int size = stack_arg_size(at);
			spos += (-spos) & (size - 1);
			memcpy((char*)vargs.stack + spos, &iv, size);
			spos += size;
		}
	}
	int sp = (spos + HL_WSIZE - 1) / HL_WSIZE;
	if( sp & 1 ) sp++; // align stack
	switch( t->fun->ret->kind ) {
	case HUI8:
	case HUI16:
	case HI32:
	case HBOOL:
		ret->v.i = ((int (*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
		return &ret->v.i;
	case HI64:
	case HGUID:
		ret->v.i64 = ((int64 (*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
		return &ret->v.i64;
	case HF32:
		ret->v.f = ((float (*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
		return &ret->v.f;
	case HF64:
		ret->v.d = ((double (*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
		return &ret->v.d;
	default:
		return ((void *(*)(void *, void *, int))call_jit_c2hl)(f, &vargs, sp);
	}
}

static vdynamic *callback_hl2c( vclosure_wrapper *c, char *stack_args, void **regs ) {
	vdynamic *args[MAX_ARGS];
	int nargs = c->cl.t->fun->nargs;
	if( nargs > MAX_ARGS )
		hl_error("Too many arguments for wrapped call");
	int rp = 0, fp = 0, spos = 0;
	rp++; // skip fptr in HL64 - was passed as arg0
	if( IS_WINCALL64 ) fp++;
	for(int i=0;i<nargs;i++) {
		hl_type *t = c->cl.t->fun->args[i];
		int creg = get_next_reg(t,&rp,&fp);
		if( creg < 0 ) {
			int size = stack_arg_size(t);
			spos += (-spos) & (size - 1);
			args[i] = hl_is_dynamic(t) ? *(vdynamic**)(stack_args + spos) : hl_make_dyn(stack_args + spos,t);
			spos += size;
		} else if( hl_is_dynamic(t) ) {
			args[i] = *(vdynamic**)(regs + creg);
		} else if( t->kind == HF32 || t->kind == HF64 ) {
			args[i] = hl_make_dyn(regs + arg_reg_count + creg,&hlt_f64);
		} else {
			args[i] = hl_make_dyn(regs + creg,t);
		}
	}
	return hl_dyn_call(c->wrappedFun,args,nargs);
}

void *hl_jit_wrapper_ptr( vclosure_wrapper *c, char *stack_args, void **regs ) {
	vdynamic *ret = callback_hl2c(c, stack_args, regs);
	hl_type *tret = c->cl.t->fun->ret;
	switch( tret->kind ) {
	case HVOID:
		return NULL;
	case HUI8:
	case HUI16:
	case HI32:
	case HBOOL:
		return (void*)(int_val)hl_dyn_casti(&ret,&hlt_dyn,tret);
	case HI64:
	case HGUID:
		return (void*)(int_val)hl_dyn_casti64(&ret,&hlt_dyn);
	default:
		return hl_dyn_castp(&ret,&hlt_dyn,tret);
	}
}

double hl_jit_wrapper_d( vclosure_wrapper *c, char *stack_args, void **regs ) {
	vdynamic *ret = callback_hl2c(c, stack_args, regs);
	return hl_dyn_castd(&ret,&hlt_dyn);
}

void *hl_jit_code( jit_ctx *ctx, hl_module *m, int *codesize, hl_debug_infos **debug, hl_module *previous ) {
	hl_codegen_flush_consts(ctx);
	jit_code_append(ctx);
	int size = ctx->out_pos;
	if( size & 4095 ) size += 4096 - (size&4095);
	unsigned char *code = (unsigned char*)hl_alloc_executable_memory(size);
	if( code == NULL ) return NULL;
	memcpy(code,ctx->output,size);
	*codesize = size;
	*debug = m->jit_debug;
	ctx->final_code = code;
	hl_emit_final(ctx);
	hl_codegen_final(ctx);
	hl_flush_executable_memory(code, size);
	arg_reg_count = ctx->cfg.regs.nargs;
	arg_fp_count = ctx->cfg.floats.nargs;
	hl_jit_stub_regs = ctx->cfg.stub_regs;
	min_native_stack_args_size = ctx->cfg.min_native_stack_args_size;
	call_jit_c2hl = ctx->final_code + ctx->code_funs.c2hl;
	call_jit_hl2c = ctx->final_code + ctx->code_funs.hl2c;
#	ifdef WIN64_UNWIND_TABLES
	ctx->mod->unwind_table_size = ctx->fdef_index;
#	endif
	hl_setup.get_wrapper = default_wrapper;
	hl_setup.static_call = callback_c2hl;
	return code;
}

void hl_jit_patch_method( void *old_fun, void **slot ) {
	unsigned char *b = (unsigned char*)old_fun;
	unsigned long long addr = (unsigned long long)(int_val)slot;
	*b++ = 0x48;
	*b++ = 0xB8;
	for(int i=0;i<8;i++)
		*b++ = (unsigned char)(addr >> (i * 8));
	*b++ = 0xFF;
	*b++ = 0x20;
}
